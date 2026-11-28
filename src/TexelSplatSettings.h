#pragma once

// 2.5D Camera: perspective-stable pixel art by texel splatting (after dylanebert/texel-splatting,
// MIT). Scene geometry is captured into a cubemap from a grid-snapped probe origin and each
// cubemap texel is drawn back to the screen as a world-space quad. Cubemap indexing gives
// rotation stability, snapping the origin gives translation stability.
struct TexelSplatSettings {
    bool enabled = false;
    // Texels along one cubemap face edge. Lower is chunkier. 256 is roughly 5-6 screen pixels
    // per texel at 1080p with a 60 degree field of view.
    int resolution = 256;
    // World-space spacing of the snapped probe origins. Larger cells are more stable but leave
    // more area the probe cannot see.
    float gridSize = 1.0f;
    // A probe at the camera position that fills geometry the grid probe never saw. It does not
    // shimmer-lock, so it only shows where the grid probe has holes.
    bool eyeProbe = true;
    // How far behind the grid probe the eye probe is pushed (fraction of distance), so the
    // stable probe wins wherever both see the same surface.
    float eyeProbeBias = 0.03f;
    // Seconds spent dithering between the old and new grid probe after the origin snaps.
    float transitionSeconds = 0.2f;
    // Frames between grid probe re-renders while the origin stays put (1 = every frame, so
    // dynamic objects animate; higher saves GPU time).
    int updateInterval = 1;
    // Keep 2.5D objects (quad sprites, Sprite25D, 2D particle systems) out of the cubemap capture
    // and draw them at full resolution over the splatted scene instead, depth-tested against it.
    bool excludeSprites = true;
    // Each texel becomes a block this many texel-widths deep (1 = cube, 0 = flat quad), with
    // its sides shaded by blockShade so pixels read as 3D blocks at depth steps.
    float blockDepth = 1.0f;
    float blockShade = 0.35f;
    // OKLab lightness bands per texel (0 = off).
    int posterizeBands = 0;
    // Lightness shift on silhouette edges (darkens) and creases (lightens convex, darkens concave).
    float outlineStrength = 0.35f;
    float creaseStrength = 0.15f;
};
