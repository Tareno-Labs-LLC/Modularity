#version 330 core

// 2.5D Camera (texel splatting). Flat colour per texel quad. When the grid probe has just
// snapped to a new origin, the old and new probes are crossfaded with a 4x4 Bayer dither:
// uRole 1 keeps the new probe where bayer < uBlend, uRole 2 keeps the old probe elsewhere.

flat in vec3 vColor;
flat in vec3 vFront;   // front face direction of the block, 0 for flat quads and sky
in vec3 vWorld;

uniform vec3 uCameraPos;
uniform float uBlockShade;  // how strongly block sides differ from their front

uniform int uRole;     // 0 = opaque, 1 = incoming grid probe, 2 = outgoing grid probe
uniform float uBlend;  // 0..1, share of the incoming probe

layout (location = 0) out vec4 FragColor;

float bayer4(ivec2 p)
{
    const int kMatrix[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    return (float(kMatrix[(p.y & 3) * 4 + (p.x & 3)]) + 0.5) / 16.0;
}

void main()
{
    if (uRole != 0) {
        float threshold = bayer4(ivec2(gl_FragCoord.xy));
        bool incomingVisible = threshold < uBlend;
        if ((uRole == 1) != incomingVisible)
            discard;
    }
    vec3 color = vColor;
    if (uBlockShade > 0.0 && dot(vFront, vFront) > 0.0) {
        // Block faces are flat, so the screen-space derivative gives their exact normal.
        vec3 n = normalize(cross(dFdx(vWorld), dFdy(vWorld)));
        if (dot(n, uCameraPos - vWorld) < 0.0)
            n = -n;
        if (abs(dot(n, vFront)) < 0.85) {
            // A side: its normal lies on a world axis other than the front's. Light it from
            // above and slightly to the side so stacked pixels read as 3D blocks.
            vec3 side = n - vFront * dot(n, vFront);
            vec3 a = abs(side);
            side = (a.x >= a.y && a.x >= a.z) ? vec3(sign(side.x), 0.0, 0.0)
                 : (a.y >= a.z) ? vec3(0.0, sign(side.y), 0.0)
                                : vec3(0.0, 0.0, sign(side.z));
            const vec3 kLight = vec3(0.348, 0.795, 0.497);
            color *= clamp(1.0 + uBlockShade * (dot(side, kLight) - 0.2), 0.2, 1.6);
        }
    }
    FragColor = vec4(color, 1.0);
}
