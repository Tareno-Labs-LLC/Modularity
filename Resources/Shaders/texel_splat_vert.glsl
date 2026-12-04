#version 330 core

// 2.5D Camera (texel splatting). One draw per on-screen texel rectangle of a cubemap face, one
// instance per texel, four vertices per instance
// (triangle strip). Positions are rebuilt from the stored axial depth, so no vertex buffers
// exist: world position p = origin + d * dir(face, u, v), where the face axis component of
// dir is 1 and d is therefore the Chebyshev distance from the probe origin.
//
// Everything that changes colour (posterize, outlines, creases) is computed per texel from
// cubemap neighbours only, so it is camera independent and does not shimmer.

uniform sampler2DArray uColor;
uniform sampler2DArray uDepth;

uniform mat4 uViewProj;
uniform vec3 uCameraPos;
uniform vec3 uOrigin;
uniform int uRes;
uniform int uLayerBase;
uniform int uFace;             // cubemap face drawn by this call
uniform int uTileX;            // first texel (x, y) of the rectangle drawn by this call (on-screen part of the face)
uniform int uTileY;
uniform int uTileWidth;        // rectangle width in texels; one instance per texel, row-major
uniform float uNear;
uniform float uFar;
uniform float uDepthBias;      // 0 for grid probes, > 0 pushes the eye probe behind them
uniform float uPosterBands;    // 0 = off
uniform float uOutline;
uniform float uCrease;
uniform float uBleed;          // max eye shift (world units) the grid probe must cover; 0 when the eye probe fills holes
uniform float uBlockDepth;     // 0 = flat quads, otherwise block thickness in texel widths

flat out vec3 vColor;
flat out vec3 vFront;   // direction the block's front face looks (towards the probe); 0 for sky
out vec3 vWorld;

// Cube as one 14-vertex triangle strip; corner bits: x = +right, y = +up, z = +depth.
const int kCubeStrip[14] = int[14](6, 7, 4, 5, 1, 7, 3, 6, 2, 4, 0, 1, 2, 3);

// Face basis, identical to the C++ face cameras: forward, up, right = cross(forward, up).
const vec3 kForward[6] = vec3[6](
    vec3( 1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0,-1, 0), vec3(0, 0, 1), vec3(0, 0,-1));
const vec3 kUp[6] = vec3[6](
    vec3(0, 1, 0), vec3(0, 1, 0), vec3(0, 0,-1), vec3(0, 0, 1), vec3(0, 1, 0), vec3(0, 1, 0));

// Slope change of inverse depth per texel above which a neighbour counts as a discontinuity
// (inverse depth is affine across any plane, so planes never trigger it however oblique).
const float kDiscontinuitySlope = 6.0;
// Neighbour must be this much farther before the texel is drawn as a silhouette outline.
const float kSilhouetteRatio = 1.15;
const float kFreeExpand = 0.35;
const float kConstrainedExpand = 0.06;
// Longest bleed under a silhouette, in half-texels.
const float kMaxBleed = 24.0;

const float kSkyDepth = 0.9999999;

float linearDepth(float zb)
{
    float z = zb * 2.0 - 1.0;
    return 2.0 * uNear * uFar / (uFar + uNear - z * (uFar - uNear));
}

float fetchInvDepth(ivec2 t, int face, out bool sky)
{
    t = clamp(t, ivec2(0), ivec2(uRes - 1));
    float zb = texelFetch(uDepth, ivec3(t, uLayerBase + face), 0).r;
    sky = zb >= kSkyDepth;
    return sky ? 0.0 : 1.0 / linearDepth(zb);
}

vec3 toOklab(vec3 c)
{
    c = max(c, vec3(0.0));
    float l = 0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b;
    float m = 0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b;
    float s = 0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b;
    l = pow(l, 1.0 / 3.0);
    m = pow(m, 1.0 / 3.0);
    s = pow(s, 1.0 / 3.0);
    return vec3(0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
                1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
                0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s);
}

vec3 fromOklab(vec3 c)
{
    float l = c.x + 0.3963377774 * c.y + 0.2158037573 * c.z;
    float m = c.x - 0.1055613458 * c.y - 0.0638541728 * c.z;
    float s = c.x - 0.0894841775 * c.y - 1.2914855480 * c.z;
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    return max(vec3(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
                    -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                    -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s), vec3(0.0));
}

// Expansion (in half-texels) of one side of the quad. Discontinuous sides grow freely, the
// depth buffer resolves the overlap; continuous sides barely grow so that neighbouring
// quads at similar depth do not z-fight.
float sideExpand(float invNeighbour, float invOpposite, float invCenter, float constrained)
{
    float second = invNeighbour + invOpposite - 2.0 * invCenter;
    float slopeJump = abs(second) / (invCenter * 2.0 / float(uRes));
    bool discontinuous = slopeJump > kDiscontinuitySlope;
    bool thisSide = abs(invNeighbour - invCenter) >= abs(invOpposite - invCenter);
    float expand = (discontinuous && thisSide) ? kFreeExpand : constrained;
    // Without an eye probe nothing fills the area an eye shift uncovers beside a silhouette.
    // Let the farther surface continue underneath the nearer one so the ray passes through
    // the object to whatever is behind it. The depth test keeps it hidden until needed.
    if (uBleed > 0.0 && discontinuous && thisSide && invNeighbour > invCenter)
        expand += min(uBleed * (invNeighbour - invCenter) * float(uRes), kMaxBleed);
    return expand;
}

void main()
{
    int face = uFace;
    ivec2 t = ivec2(uTileX, uTileY) + ivec2(gl_InstanceID % uTileWidth, gl_InstanceID / uTileWidth);

    vec3 F = kForward[face];
    vec3 U = kUp[face];
    vec3 R = cross(F, U);

    float h = 1.0 / float(uRes);
    vec2 uv = (vec2(t) + 0.5) * (2.0 * h) - 1.0;

    float zb = texelFetch(uDepth, ivec3(t, uLayerBase + face), 0).r;
    bool sky = zb >= kSkyDepth;
    float d = sky ? 1.0 : linearDepth(zb);

    vec3 centerDir = F + R * uv.x + U * uv.y;
    vec3 centerWorld = sky ? uCameraPos + centerDir * 100.0 : uOrigin + d * centerDir;
    if (!sky && uDepthBias > 0.0)
        centerWorld = uCameraPos + (centerWorld - uCameraPos) * (1.0 + uDepthBias);

    // Texels well outside the view cannot contribute; skip their neighbour work.
    vec4 centerClip = uViewProj * vec4(centerWorld, 1.0);
    float guard = centerClip.w * min(1.3 + 32.0 * h, 3.0);
    if (centerClip.w <= 0.0 || abs(centerClip.x) > guard || abs(centerClip.y) > guard) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        vColor = vec3(0.0);
        vFront = vec3(0.0);
        vWorld = vec3(0.0);
        return;
    }

    bool skyL, skyR, skyD, skyU;
    float invC = sky ? 0.0 : 1.0 / d;
    float invL = fetchInvDepth(t + ivec2(-1, 0), face, skyL);
    float invR = fetchInvDepth(t + ivec2( 1, 0), face, skyR);
    float invD = fetchInvDepth(t + ivec2(0, -1), face, skyD);
    float invU = fetchInvDepth(t + ivec2(0,  1), face, skyU);

    vec3 color = texelFetch(uColor, ivec3(t, uLayerBase + face), 0).rgb;

    float exL = kFreeExpand, exR = kFreeExpand, exD = kFreeExpand, exU = kFreeExpand;
    if (sky) {
        // Sky texels all sit at "infinity", so they only need to meet their neighbours, plus
        // (without an eye probe) continue under any object beside them.
        exL = exR = exD = exU = kConstrainedExpand;
        if (uBleed > 0.0) {
            float k = uBleed * float(uRes);
            if (!skyL) exL += min(k * invL, kMaxBleed);
            if (!skyR) exR += min(k * invR, kMaxBleed);
            if (!skyD) exD += min(k * invD, kMaxBleed);
            if (!skyU) exU += min(k * invU, kMaxBleed);
        }
    } else {
        vec3 viewDir = normalize(centerWorld - uCameraPos);
        float grazing = clamp(1.0 / max(abs(dot(viewDir, F)), 0.2), 1.0, 5.0);
        float constrained = min(kConstrainedExpand * grazing, 0.3);
        exL = sideExpand(invL, invR, invC, constrained);
        exR = sideExpand(invR, invL, invC, constrained);
        exD = sideExpand(invD, invU, invC, constrained);
        exU = sideExpand(invU, invD, invC, constrained);

        // Per-texel shading: OKLab posterize and outlines.
        float invScale = invC * 2.0 / float(uRes);
        float secondX = (invL + invR - 2.0 * invC) / invScale;
        float secondY = (invD + invU - 2.0 * invC) / invScale;
        float strongest = abs(secondX) > abs(secondY) ? secondX : secondY;
        bool silhouette = false;
        // A neighbour that is sky or much farther marks this texel as the near side of an edge.
        if (abs(strongest) > kDiscontinuitySlope) {
            float limit = invC / kSilhouetteRatio;
            silhouette = skyL || skyR || skyD || skyU ||
                         invL < limit || invR < limit || invD < limit || invU < limit;
        }
        vec3 lab = toOklab(color);
        if (uPosterBands > 0.5)
            lab.x = floor(lab.x * uPosterBands + 0.5) / uPosterBands;
        if (silhouette) {
            lab.x -= uOutline * 0.5;
        } else if (abs(strongest) > 0.3 && abs(strongest) <= kDiscontinuitySlope) {
            // Convex ridge (centre nearer than neighbours) lightens, concave crease darkens.
            lab.x += (strongest < 0.0 ? 1.0 : -1.0) * uCrease * 0.5;
        }
        color = (uPosterBands > 0.5 || silhouette || abs(strongest) > 0.3) ? fromOklab(vec3(max(lab.x, 0.0), lab.yz)) : color;
    }
    vColor = color;

    // Corner of the quad (z = 0) or of the block (z = 1 is the back, away from the probe).
    int c = uBlockDepth > 0.0 ? kCubeStrip[gl_VertexID] : (gl_VertexID & 3);
    vec2 corner = vec2((c & 1) == 0 ? -1.0 : 1.0, (c & 2) == 0 ? -1.0 : 1.0);
    float back = ((c >> 2) & 1) == 1 ? 1.0 : 0.0;
    float ex = corner.x < 0.0 ? exL : exR;
    float ey = corner.y < 0.0 ? exD : exU;
    vec2 cuv = uv + corner * h * (1.0 + vec2(ex, ey));
    vec3 dir = F + R * cuv.x + U * cuv.y;

    if (sky) {
        vec3 skyWorld = uCameraPos + dir * 100.0;
        vec4 clip = uViewProj * vec4(skyWorld, 1.0);
        clip.z = clip.w * 0.999999;
        gl_Position = clip;
        vWorld = skyWorld;
        vFront = vec3(0.0);
    } else {
        // One texel is d * 2h wide at depth d, so a depth of d * 2h makes the block a cube.
        float depth = d + back * uBlockDepth * d * 2.0 * h;
        vec3 world = uOrigin + depth * dir;
        if (uDepthBias > 0.0)
            world = uCameraPos + (world - uCameraPos) * (1.0 + uDepthBias);
        gl_Position = uViewProj * vec4(world, 1.0);
        vWorld = world;
        vFront = uBlockDepth > 0.0 ? -F : vec3(0.0);
    }
}
