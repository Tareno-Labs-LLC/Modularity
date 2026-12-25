# World component (streamed open worlds, ocean)

`hasWorld` + `WorldComponent` on any object (normally an Empty) turns a scene into a streamed open world: a `.moduworld`
geography definition is turned into terrain tiles around the viewer, plus an infinite animated ocean. Nothing the streamer
creates is part of the scene (no hierarchy entries, never serialised). Source: `src/World/`.

## Data: `.moduworld`

Text file (see `World::Serialize`), +X east, +Z south, metres. Layers are separate on purpose:

| line | meaning |
|---|---|
| `seed`, `sectorSize`, `bounds`, `seaLevel`, `coastWobble` | global settings. The footprint (`bounds`) is a *window*: it never changes heights. |
| `coast x,z ...` | LAND polygon. Everything outside the polygon is ocean. Extend it far past the window so inland edges are not shorelines. |
| `region id|name|devLevel|points` | named / political regions (metadata only; never drive terrain) |
| `reservation id|region|centre|halfSize|rot|baseHeight|useNatural|blend|margin|protected` | flat, protected construction areas (mall, The Waking Soul). Core is exactly flat, blends smoothly into the land. |
| `mountain`, `river`, `sand` | shaping layers |

`Generator::Height(x, z)` is a pure function of the definition: deterministic, seam-free, independent of the window size.
Heights never change when the world is enlarged. `tools/world-preview/world_preview.cpp` renders previews and runs self-tests.

## Streaming (`World::Streamer`)

* Quadtree of tiles, 256 m (level 0) to 8 km (level 5), every tile `fineResolution`² samples, so detail halves per level.
* A tile splits into four finer tiles within `splitFactor * size` of the viewer. Tiles are generated on worker threads and
  integrated on the main thread (`tilesPerFrame`). A tile being replaced stays visible until its replacements are ready.
* Level-0 tiles within `collisionDistance` get a Jolt heightfield (`IPhysicsBackend::addStreamedTerrain`), removed with hysteresis.
* Tiles are drawn by the normal Terrain renderer (`Renderer::setStreamedTerrain`): shadows, grass, fog, layers (shared arrays).
* `Streamer::collisionReadyAt(x, z, r)` tells quick travel / flight when the ground under a destination is ready.
* Debug: `MODU_WORLD_LOG=1` prints tile / memory / timing stats every 1.5 s.

## Ocean (`RenderOcean.cpp`, `ocean_vert.glsl`, `frag.glsl?MODU_OCEAN`)

Camera-centred clipmap (11 rings, up to ~65 km), Gerstner waves (`World/OceanWaves.h`, also usable for gameplay:
`World::SampleOceanSurface` returns height + normal at any point), depth shading from two baked ground-height grids,
shoreline foam, crest foam, sun glints, fog. Settings are the `worldOcean*` keys.

## Scene keys

`worldDefinition`, `worldViewDistance`, `worldCollisionDistance`, `worldSplitFactor`, `worldMaxCollisionTiles`, `worldTileCache`,
`worldTilesPerFrame`, `worldWorkers`, `worldTileResolution`, `worldStreamInEditor`, `worldOverrideMall` / `worldMallCenter` /
`worldMallHalfSize` / `worldMallRotation` (move the mall reservation without editing the file), `worldLayer<N>Albedo|Normal|Tiling|NormalStrength|Tint`
(R grass, G forest floor, B sand, A rock), `worldOcean*`.

## Props: vegetation, roads, streetlights

Fine (level 0) tiles also carry an **Instancer component** filled by `World::GenerateVegetation` (pure function of the definition,
so placement is identical whichever tile or load order produced it). The prototype library is the Instancer of the scene object named
by `worldVegetationLibrary` ("World Vegetation Library"); each prototype's template object is classified by name:
`Oak...`/`Tree...` trees (forest density regions, slope / sand / river / road / reservation rules, groves and clearings), `bush`, `fern`,
`rock`, `log`, `Road_Highway` / `Road_Main` / `Road_Minor` (4 m surface segments laid along road splines, oriented to the carved
slope) and `Streetlight` (every 36 m, alternating sides, only on roads flagged `lit`). Draw / shadow distances come from the library
prototypes, so tuning them in the normal Instancer inspector tunes the whole world. `worldVegetationDensity` scales tree density
(use it for the Quest tier). Add a new prop = add a template object under a disabled parent + a prototype on the library object.

## Roads (`road id|class|width|lit|points`)

The generator carves a smooth, slope-limited profile along every road (`Generator::Height`): flat across the surface, an embankment
on the shoulder, kept above the sea. Class 0 highway / 1 main / 2 minor / 3 gravel / 4 trail (3 and 4 have no surface prop yet).
Roads end at the playable window's edge without a shoreline, and the south-east highway ends at the edge of The Waking Soul reservation.
Far tiles paint road corridors into the rock channel so they read as grey lines.

## Points of interest (`poi id|kind|x,z|yaw|radius|quickTravel`)

Spawns, lobbies and quick-travel destinations (`Streamer::pois()`); ground height from `Generator::Height`.

## Flight-aware streaming

`Streamer` smooths the viewer speed; above 25 m/s it also requests the fine tiles (levels 0-2) around the position `4 s` ahead
(max 3 km), so detail is already built on arrival. Verified only by code inspection and desktop tests with a static camera.

## Distant forest (mesh trees + impostors)

Tile level 0 carries the real Oak meshes (Instancer, LOD0 -> LOD1 at the library prototype's `lodDistance`) with a per-instance rank in
`InstancerInstance::tint`. Between `worldTreeMeshDistance` and `worldTreeMeshFadeDistance` mesh trees are thinned by rank (Renderer's instancer
gather); `billboard_vert.glsl` draws exactly the dropped ones as camera-facing impostors (8-view atlas of the real Oak model, dithered crossfade),
so nothing is drawn twice. Tile levels 1..`worldTreeBillboardLevels` hold fewer, larger impostors (spacing x2.2 / x4.8 / x10); L0 impostors thin
to 30 % and grow beyond ~1.2 km. Coarse terrain tiles (>= 1 km) paint forest as grass-green. Counts: `MODU_WORLD_LOG=1` prints meshes / impostors.
Tree density: `worldForestMaxTph` (trees per hectare at forest-mask 1.0; sparse ~150, medium ~350, dense ~650-900, very dense 900-1100) x `worldVegetationDensity`.
Understory (ferns, bushes, rocks, stumps) comes from the same library: name templates `Fern*`, `Bush*`/`Shrub*`, `Rock*`, `Stump*`/`Log*`.
Library authoring: `python3 Tools/Chimpville/build_library.py` (idempotent); Poly Haven fetch: `Tools/Chimpville/polyhaven_fetch.py <id>`.

## Streetlights at night

Lamp = Poly Haven street_lamp_01 (template "Streetlight"). The Engine pools the 16 nearest lamps onto the scene's `Streetlight Pool NN` point lights
(no shadows) and drives the bulb emission from the scene time of day (night: t < 0.3 or > 0.7). Settings: `worldStreetlightStrength / Intensity / Range`.

## Debug / measurement switches

* `MODU_WORLD_LOG=1` tile + impostor + mesh counts, vegetation prototypes. `MODU_TERRAIN_LOG`, `MODU_GRASS_LOG`.
* `MODU_TERRAIN_BUILD_BUDGET=100000` ONLY for offline screenshots (autoshot renders a handful of frames).
* `MODU_WORLD_TEST=1` (with `--play`): downward raycasts vs the generator.
* `MODU_WORLD_SAVETEST=1` + `MODU_WORLD_BENCH_SCENE=<copy>`: save-and-exit serialization round trip (use a COPY of the scene).
* `MODU_WORLD_BENCH_SCENE=<scene> MODU_WORLD_BENCH=<forest_ground|forest_fly|high_altitude|rapid_flight|town|coast>[,seconds]`: sustained benchmark.
