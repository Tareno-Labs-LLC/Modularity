# Baked GI and Bake Areas

Baked GI stores indirect light in a grid of light probes, and the light of lights set to **Baked** in a
much finer layer along surfaces. At runtime a surface reads a few texels from them instead of running
the live voxel GI or shading those lights per pixel. It works in the player and on GLES; the fine layer
is desktop only, so GLES shows Baked lights at probe resolution.

Only objects marked **Invariable** contribute to a bake.

## Scene bake

**Environment > Baked GI > Bake GI** covers every enabled Invariable object and writes
`Assets/Baked/GI/<Scene>.modugi`.

| Setting | What it does |
|---|---|
| Probe Spacing | Distance between probes, which carry bounced light, and Baked lights on moving objects. A grid holds up to 2 million probes with Baked lights and 4 million without; past that the spacing is raised to fit, and the status line says so. |
| Bake Resolution | Detail of the bake, 64 to 4096 in steps of 32: how fine Baked lights and their shadows are on surfaces, and the voxels used for bounced light. |

Bake Resolution is three-dimensional, so 4096 cannot be one volume: it would need over a terabyte of
video memory. Up to 512 the bake uses one volume per tile. Above 512 it adds a detail pass of small
volumes at the requested voxel size, each surrounded by the 512 volume so that light and shadows from
further away still arrive. Higher values catch thin walls and small gaps. Voxels stop shrinking at 1/16
of the probe spacing, so a small area may use fewer than asked; the status line gives the size used.

While baking, the editor is paused behind a progress window with the time left. **Cancel** or **Esc** stops
it and anything queued after it. A cancelled bake keeps the previous one.

## Baked lights

Lights set to **Baked** are ray traced against the real triangles of the Invariable objects. Each point on
a surface stores the light that arrives, where it comes from and how enclosed it is, so normal maps,
highlights and contact shading work as they do with live lights.

- The status line gives the size of a sample, for example "baked lights at 1.9 cm on surfaces". It is
  between 1.5 and 10 cm. Large areas get larger samples, because the layer is kept under 192 MB of video
  memory; bake them as several areas for finer shadows.
- **Soft Shadows** and **Shadow Softness** set the size of the light source, in metres for point and spot
  lights. Softer shadows also hide the sample size better. Area lights use their own size.
- Baked lights always cast shadows, also with Cast Shadows off. Shadow Opacity still applies (not for
  directional lights); its distance settings do not.
- Only Invariable objects cast baked shadows and show the fine layer. Mark furniture that never moves
  Invariable. Everything else, and Invariable materials with an alpha cutoff, takes its light from the
  probes.
- Project shaders that do not sample the bake, such as foliage, are lit by Baked lights as live lights
  without shadows.

A bake from an older version keeps its old look until it is baked again. Older players cannot read
bakes with a fine layer; they need to be exported again.

## Bake areas

Add **Rendering > Bake Config** to the parent of an area, such as one map or one building. The
Invariable objects below it get their own probe grid and file, so each area can use a finer spacing and
be re-baked without touching the rest.

| Setting | What it does |
|---|---|
| Tag | Names the area in the editor and in its file names. |
| Probe Spacing, Bake Resolution | Override the scene's values for this area. |
| Include Surroundings | On: geometry and lights outside the area still affect its light. Off: the area is baked as if nothing else existed. Turn it off for areas that share the same space, or one blocks the light of the other. |
| Keep Variants Loaded | On: all variants stay in video memory and switch instantly. Off: the next one is loaded in the background when needed. |

Which grid lights an object:

- Invariable objects use the nearest Bake Config above them.
- Moving objects use the smallest area they are inside.
- Everything else uses the scene bake. Without a scene bake, Invariable objects use the area around them.

Areas use the **Use Baked GI** switch and the intensity settings of the Environment panel. Live voxel GI
is off while any bake is in use, so bake the scene too if areas do not cover everything.

## Variants

A variant is a separate bake for a state of the scene, such as day and night. Each has a
**When Enabled** object:

1. Put the day lights under one object and the night lights under another.
2. Add two variants and drag those objects into their When Enabled slots.
3. Press **Bake All Variants**. Each variant is baked with its object enabled and the other variants'
   objects disabled; the Hierarchy is then put back as it was.

In the game, enabling the night object shows the night bake. The first variant whose object is enabled
wins; a variant with an empty slot is used when no other applies. The previous bake stays visible until
the next has loaded.

Copying or duplicating an area clears its bakes, because they belong to the original's position.

## Command line

`MODU_GI_BAKE_ON_LOAD=1` bakes the scene after the project opens, `MODU_GI_BAKE_ON_LOAD=areas` bakes all
areas and variants. With `MODU_GI_EXIT_AFTER_BAKE=1` the editor then saves the scene and quits.

## File size and loading

Bakes are saved compressed, without loss, at about a quarter of their former size. Bakes from older
versions still load, and baking again replaces them with a compressed file. To convert a file without
baking, run `tools/gibake-selftest/run.sh --pack old.modugi new.modugi`. Builds of the engine from before
this change cannot read compressed bakes, so update the player together with the bakes.

While a scene loads, the bakes it shows first are read in the background if they fit in a third of the
free memory.
