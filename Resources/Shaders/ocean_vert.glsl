#version 330 core

// Infinite ocean (OceanRenderer.cpp): camera-centred clipmap generated from gl_VertexID / gl_InstanceID, no vertex
// data. Instance = ring level; level k has cells of base * 2^k, snapped to its own grid so nothing swims, with the
// middle cut out for the finer ring inside it. The surface is displaced by Gerstner waves evaluated at the
// undisplaced grid point (world-space function of position and time only: identical for both eyes). Vertices that
// sit on the odd lattice points of a ring are morphed toward the coarse surface near the ring's outer edge, so
// neighbouring levels meet without cracks.

uniform mat4 view;
uniform mat4 projection;
uniform vec3 oceanCamera;
uniform vec4 oceanGrid;       // x cells per side per level (multiple of 8), y base cell (m), z sea level, w ring count
uniform vec4 oceanWaveA[6];   // dir.x, dir.z, k, amplitude
uniform vec4 oceanWaveB[6];   // phase offset (rad), steepness Q, 0, 0

out vec3 FragPos;
out vec3 Normal;
out vec2 TexCoord;

vec3 oceanDisplace(vec2 p)
{
    vec3 d = vec3(0.0);
    for (int i = 0; i < 6; ++i) {
        vec4 a = oceanWaveA[i];
        vec4 b = oceanWaveB[i];
        float th = a.z * (a.x * p.x + a.y * p.y) - b.x;
        float c = cos(th);
        d.x += b.y * a.w * a.x * c;
        d.z += b.y * a.w * a.y * c;
        d.y += a.w * sin(th);
    }
    return d;
}

void main()
{
    int m = int(oceanGrid.x);
    int level = gl_InstanceID;
    int quad = gl_VertexID / 6;
    int corner = gl_VertexID % 6;
    int qx = quad % m;
    int qz = quad / m;
    int cx = (corner == 1 || corner == 4 || corner == 5) ? 1 : 0;
    int cz = (corner == 2 || corner == 3 || corner == 5) ? 1 : 0;
    int ix = qx + cx - m / 2;
    int iz = qz + cz - m / 2;

    float cell = oceanGrid.y * exp2(float(level));
    // Cut the middle out for the finer ring; the cut is one coarse cell smaller than the finer ring so the
    // snapping offset between levels can never open a gap.
    if (level > 0) {
        int hole = m / 4 - 1;
        int qcx = qx - m / 2;
        int qcz = qz - m / 2;
        if (qcx >= -hole && qcx < hole && qcz >= -hole && qcz < hole) {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            FragPos = vec3(0.0);
            Normal = vec3(0.0, 1.0, 0.0);
            TexCoord = vec2(0.0);
            return;
        }
    }

    vec2 snap = floor(oceanCamera.xz / (2.0 * cell)) * (2.0 * cell);
    vec2 p = snap + vec2(float(ix), float(iz)) * cell;
    vec3 disp = oceanDisplace(p);

    // Geomorph toward the coarse lattice over the outer 20% of the ring.
    float half_ = 0.5 * float(m) * cell;
    float edge = max(abs(p.x - snap.x), abs(p.y - snap.y)) / half_;
    float morph = clamp((edge - 0.8) / 0.2, 0.0, 1.0);
    if (morph > 0.0) {
        bool ox = (ix & 1) != 0;
        bool oz = (iz & 1) != 0;
        if (ox || oz) {
            vec3 avg;
            if (ox && oz) {
                avg = 0.25 * (oceanDisplace(p + vec2(cell, cell)) + oceanDisplace(p + vec2(-cell, cell)) +
                              oceanDisplace(p + vec2(cell, -cell)) + oceanDisplace(p + vec2(-cell, -cell)));
            } else if (ox) {
                avg = 0.5 * (oceanDisplace(p + vec2(cell, 0.0)) + oceanDisplace(p + vec2(-cell, 0.0)));
            } else {
                avg = 0.5 * (oceanDisplace(p + vec2(0.0, cell)) + oceanDisplace(p + vec2(0.0, -cell)));
            }
            // The lattice point itself moves to the midpoint between its even neighbours.
            disp = mix(disp, avg, morph);
        }
    }

    vec3 world = vec3(p.x + disp.x, oceanGrid.z + disp.y, p.y + disp.z);
    FragPos = world;
    Normal = vec3(0.0, 1.0, 0.0);
    TexCoord = p;
    gl_Position = projection * view * vec4(world, 1.0);
}
