#version 430 core
// Voxel GI: first level of the anisotropic radiance mips (VCTRenderer's
// aniso_mipmapbase). Each half-resolution voxel stores six values, one per
// viewing direction, each the 2x2x2 children composited front to back along
// that direction. A wall lit on one side therefore reads bright from that side
// and dark from the other at every coarser level - with an ordinary mip chain
// the two averaged together and light leaked straight through it.
//
// The six directions live side by side along X in one 3D texture ("atlas"):
// face f of level L occupies x in [f*D, (f+1)*D) where D = (res/2) >> L. One
// sampler instead of six keeps the main shader inside its texture unit budget.
// Face order: 0 = -X, 1 = +X, 2 = -Y, 3 = +Y, 4 = -Z, 5 = +Z (the direction a
// cone travels; a cone moving along -X sees face 0).
layout (local_size_x = 8, local_size_y = 8, local_size_z = 8) in;

layout (rgba16f, binding = 0) uniform writeonly image3D anisoAtlas;
uniform sampler3D radianceBase;
uniform int mipDimension;
// Only the box regionMin + id is rebuilt (the whole level on a full update).
uniform ivec3 regionMin = ivec3(0);
uniform ivec3 regionSize = ivec3(1 << 20);

const ivec3 anisoOffsets[8] = ivec3[8](
    ivec3(1, 1, 1), ivec3(1, 1, 0), ivec3(1, 0, 1), ivec3(1, 0, 0),
    ivec3(0, 1, 1), ivec3(0, 1, 0), ivec3(0, 0, 1), ivec3(0, 0, 0)
);

void main()
{
    ivec3 local = ivec3(gl_GlobalInvocationID);
    if (any(greaterThanEqual(local, regionSize))) return;
    ivec3 writePos = regionMin + local;
    if (any(greaterThanEqual(writePos, ivec3(mipDimension)))) return;

    ivec3 sourcePos = writePos * 2;
    vec4 v[8];
    for (int i = 0; i < 8; ++i) {
        v[i] = texelFetch(radianceBase, sourcePos + anisoOffsets[i], 0);
    }

    int D = mipDimension;
    imageStore(anisoAtlas, writePos + ivec3(0 * D, 0, 0),
        (v[0] + v[4] * (1.0 - v[0].a) + v[1] + v[5] * (1.0 - v[1].a) +
         v[2] + v[6] * (1.0 - v[2].a) + v[3] + v[7] * (1.0 - v[3].a)) * 0.25);
    imageStore(anisoAtlas, writePos + ivec3(1 * D, 0, 0),
        (v[4] + v[0] * (1.0 - v[4].a) + v[5] + v[1] * (1.0 - v[5].a) +
         v[6] + v[2] * (1.0 - v[6].a) + v[7] + v[3] * (1.0 - v[7].a)) * 0.25);
    imageStore(anisoAtlas, writePos + ivec3(2 * D, 0, 0),
        (v[0] + v[2] * (1.0 - v[0].a) + v[1] + v[3] * (1.0 - v[1].a) +
         v[5] + v[7] * (1.0 - v[5].a) + v[4] + v[6] * (1.0 - v[4].a)) * 0.25);
    imageStore(anisoAtlas, writePos + ivec3(3 * D, 0, 0),
        (v[2] + v[0] * (1.0 - v[2].a) + v[3] + v[1] * (1.0 - v[3].a) +
         v[7] + v[5] * (1.0 - v[7].a) + v[6] + v[4] * (1.0 - v[6].a)) * 0.25);
    imageStore(anisoAtlas, writePos + ivec3(4 * D, 0, 0),
        (v[0] + v[1] * (1.0 - v[0].a) + v[2] + v[3] * (1.0 - v[2].a) +
         v[4] + v[5] * (1.0 - v[4].a) + v[6] + v[7] * (1.0 - v[6].a)) * 0.25);
    imageStore(anisoAtlas, writePos + ivec3(5 * D, 0, 0),
        (v[1] + v[0] * (1.0 - v[1].a) + v[3] + v[2] * (1.0 - v[3].a) +
         v[5] + v[4] * (1.0 - v[5].a) + v[7] + v[6] * (1.0 - v[7].a)) * 0.25);
}
