# Modularity Engine Documentation
New here? Welcome! This is the big-picture tour of Modularity: how the engine fits together, how projects and scenes work, and how you actually use the editor to make stuff. You don't need prior game-engine experience, we'll explain things as we go. (and yes, this doc is kept in sync with the real codebase, so it shouldn't lie to you.)

A couple of mental shortcuts to get you going:
- If you've touched **Unity** before, a lot will feel familiar. You build a scene out of objects, each object carries components (renderer, light, collider, script, etc.), and scripts bring it all to life.
- If you're coming from something like **Scratch**, it's the same "snap behaviors onto things and press play" idea, just with a lot more power under the hood and real code (ModuCPP is basically just simplified C# if you're familiar with that term).

**Where to start:** skim section 1 for the lay of the land, build the engine with section 2, then jump to whatever you actually want to do (make a scene, write a script, add physics). You don't have to read this top to bottom.

## 1) Overview
Modularity is a native C++ game engine with the editor built right in. At its heart are a few pieces working together:
- A **scene graph** made of `SceneObject` instances. Each one is a thing in your world (a cube, a light, a UI button) with component-style flags and data attached.
- An **OpenGL renderer** with post-processing and UI rendering.
- A **scripting system** with three flavors: high-level `ModuCPP` authoring (the friendly one), raw native C++/C shared-library scripts (the powerful one), and managed C# via Mono (experimental).
- **Pluggable 3D physics**: Jolt is the default backend, with PhysX available as an option, plus a lightweight built-in 2D simulation.
- **Audio** via miniaudio, with spatial (3D-positioned) playback and reverb zones.

Don't worry if some of those words are new, each gets its own section below.

## 2) Build and Run
### Primary build scripts
The build scripts do the heavy lifting so you don't have to memorize CMake. They install system dependencies, sync submodules, configure, build, and package for you.
- `build.sh` (Linux/macOS) and `build.bat` (Windows) build the full editor + player.
  - Initializes git submodules.
  - Builds the editor into `build/` (`build.sh`), or on Windows (`build.ps1`) keeps the CMake tree in `build/Dev-Resources/` and links the editor and player into `build/Dev-ExportedBuild/`.
  - Builds a player-only target into `player-cache/` inside that CMake tree; game exports reuse it.
  - Packages a release archive (`build/Modularity V7.0-R1 - Windows.zip` on Windows).
- `build.sh --Windows` cross-builds a Windows target from Linux using MinGW-w64.
  - Needs `x86_64-w64-mingw32-g++` or `x86_64-w64-mingw32-clang++` plus `windres`.
  - Uses the vendored GLFW MinGW toolchain file.
  - Disables Mono, PhysX, Vulkan, and libsndfile for the cross build unless you wire in Windows-target dependencies yourself.
- Android is supported too, but it's heavily work-in-progress (the runtime code lives under `src/AndroidRuntime/` if you want to see where it stands).

For the full flag list (clean builds, debug, sanitizers, packaging, CPU/ISA targets, build profiles), see `docs/Build.md` and `CLAUDE.md`. (both are human-readable, no worries!)

### CMake options
If you'd rather drive CMake directly, these are the switches worth knowing (defined in `CMakeLists.txt`):
- `MODULARITY_BUILD_EDITOR` (on by default): build the editor target. Turn it off for runtime-only/shipping builds.
- `MODULARITY_ENABLE_JOLT` (on by default): the Jolt physics backend, used for 3D physics out of the box.
- `MODULARITY_ENABLE_PHYSX`: the optional PhysX backend. If a project asks for PhysX but it wasn't compiled in, the engine quietly falls back to Jolt.
- `MODULARITY_ENABLE_ASSIMP` (on by default): import models like FBX/GLTF via Assimp.
- `MODULARITY_USE_MONO`: enable Mono embedding for managed C# scripts.
- `MODULARITY_ENABLE_VULKAN`: the experimental Vulkan backend (used when the SDK is available).
- `MODULARITY_ENABLE_SNDFILE` / `MODULARITY_ENABLE_OPUSFILE`: extra audio import formats (WAV/FLAC/etc. and Ogg/Opus).
- `MONO_ROOT`: point at a specific Mono runtime if you're not using the bundled one.

(Some defaults flip depending on platform, for example PhysX, Vulkan, Mono, and sndfile are turned off for Windows cross-builds and Android. The build scripts handle that for you.)

### Entry points
- Editor: `src/main.cpp`
- Player: `src/main_player.cpp`

Both set the working directory to the executable's location before engine init.

## 3) Project Layout
When you create a new project, Modularity sets up a consistent folder structure for you (see `Project::create`). You mostly live in `Assets/`; the rest is the engine's bookkeeping.

```
YourProject/
  Assets/
    Scenes/
    Scripts/
      Runtime/
      Editor/
    Models/
    Shaders/
    Materials/
  Library/
    CompiledScripts/
    InstalledPackages/
    ScriptTemp/
    Temp/
  ProjectUserSettings/
    ProjectLayout/
    ScriptSettings/
  Scripts/
    Managed/            # optional, created when managed C# scripting is set up
  project.modu
  scripts.modu
  packages.modu
```

The files that matter most:
- `project.modu`: project name + last opened scene.
- `scripts.modu`: native script build configuration (the legacy `Scripts.modu` name is still detected).
- `packages.modu`: script dependency manifest.
- Scenes live in `Assets/Scenes` with the `.scene` extension.

## 4) Scene Format and Serialization
A scene is just a text file handled by `SceneSerializer`, which is on purpose:
- The header carries keys like `version`, `nextId`, `timeOfDay`, and `objectCount`.
- Each object is written as an `[Object]` block of key/value pairs.
- Transforms are stored as **local** position/rotation/scale relative to the parent.

Because it's plain text, scenes diff cleanly in git and you can hand-edit them in a pinch.

## 5) Scene Objects and Components
Every object in your world is a `SceneObject`: a transform (where it is) plus a set of component flags and data (what it can do). If you know Unity's GameObject + Component model, this is that. The engine checks flags like `hasRenderer`, `hasLight`, `hasUI`, and so on to decide which systems should touch each object.

### Object types (high level)
Some of the built-in types you can drop into a scene:
- 3D primitives: `Cube`, `Sphere`, `Capsule`, `Plane`, `Torus`
- Imported meshes: `OBJMesh`, `Model` (Assimp-based)
- Lights: `DirectionalLight`, `PointLight`, `SpotLight`, `AreaLight`
- Cameras: `Camera`
- PostFX nodes: `PostFXNode`
- Sprites: `Sprite` (3D), `Sprite2D` (screen space)
- UI: `Canvas`, `UIImage`, `UISlider`, `UIButton`, `UIText`
- Misc: `Mirror`, `Empty`

### Core components
- **Transform**: position/rotation/scale, plus the local transform and parent/child relationships.
- **Renderer**: mesh type + material + textures + shader paths.
- **Light**: light type, color, intensity, range, and light-specific parameters.
- **Camera**: FOV, near/far planes, 2D settings, post-FX toggle.
- **PostFX**: global effects settings (bloom, color adjust, motion blur, vignette, chromatic aberration, AO).
- **Scripts**: one or more script components, authored as `ModuCPP`/native `C++`, `C`, or managed `C#`.

### Physics components
3D (handled by the active backend, Jolt or PhysX):
- `Rigidbody` (mass, damping, gravity, kinematic, lock rotation)
- `Collider` (box, mesh, convex mesh, capsule)

2D (built-in):
- `Rigidbody2D` (velocity, gravity)
- `Collider2D` (box, polygon, edge)
- `ParallaxLayer2D`
- `CameraFollow2D`

### Audio components
- `AudioSource` (clip path, volume, spatial, rolloff, Reverb Zone Mix, Bypass Reverb Zones)
- `ReverbZone` (shape, blend distance, priority, environmental room acoustics or the Legacy Reverb Zone parameters)

### Animation components
- `Animation` (keyframe clip, interpolation)
- `SkeletalAnimation` (GPU skinning, clip index, bone data)

### UI components
The UI component is your Canvas + UI elements:
- Anchoring, pixel positioning, size, color, text, and interaction state.
- UI elements can optionally render in 3D to a texture target.

## 6) Rendering System
The renderer is OpenGL-based and gives you:
- GPU meshes for primitives, imported models, and raw mesh assets.
- Texture and shader caching (so the same asset isn't re-uploaded every frame).
- Skybox rendering.
- Render targets for the game view and previews.
- An optional post-processing pipeline.

The default shaders live in `Renderer`:
- `Resources/Shaders/vert.glsl`
- `Resources/Shaders/frag.glsl`
- `Resources/Shaders/skinned_vert.glsl`
- Post-FX shaders under `Resources/Shaders/`

### Post-processing features
- Bloom
- Exposure/contrast/saturation/color filter
- Motion blur (history buffer)
- Vignette
- Chromatic aberration
- Ambient occlusion (screen-space)

Post-FX is enabled per camera and configured in `PostFXSettings`.

## 7) Materials and Textures
Each renderable object has:
- `MaterialProperties` (color, ambient/specular strength, shininess, texture mix)
- An optional `materialPath` for external material assets
- Albedo/overlay/normal map textures
- Per-object vertex/fragment shader overrides

## 8) Models and Meshes
Where meshes come from:
- **OBJ** via `OBJLoader` (includes triangle data, which is also used for picking and physics).
- **Assimp** via `ModelLoader` for formats like FBX/GLTF, with node hierarchies and animation data.

A mesh with several materials is one object with one material slot per material. Each slot can have its own tag (what that part of the mesh is: Concrete, Glass, ...), and a Mesh Collider can be limited to one slot, such as a tree's bark without its leaves. Models imported before that have one object per material; **Tools > Merge Material Objects** turns them into one object and keeps their tags, colliders and scripts.

Raw meshes:
- Editable mesh assets are stored as `.rmesh` and can be loaded/saved through `ModelLoader`.

## 9) Scripting
Scripting is how your objects actually *do* things. You've got three options, from friendliest to most low-level.

### Native scripting (C++ and C)
Native scripts are compiled to shared libraries and hot-loaded at runtime. A per-project `scripts.modu` controls build settings and include paths.

The important ideas:
- `ModuCPP` is the recommended way to write gameplay scripts. `.moducpp` files (and `.cpp` files that declare `public class ... : ModuNode` or `ModuBehaviour`) are transpiled into native C++ before they compile, so you get high-level syntax with native speed.
- The high-level scripting docs are split into manual pages and API reference pages under `docs/moducpp/`.
- Imports are explicit. `add ModuCPP;` brings in the core layer only; `ModuEngine`, `ModuInput`, `RMeshBuilder`, and `ModuCPP.Experimental` are separate, opt-in modules.
- C++ hooks like `Begin`, `TickUpdate`, and `Update` are called for you at the right time.
- C scripts use the C API bridge (`Modu_*` hook names in `.c` files).
- Auto-generated wrappers export `Script_Begin`, `Script_TickUpdate`, and friends when hook names are detected.
- The helper header `#include "ModuCPP"` also works in raw native C++ and hands you `Config<T>()`, `State<T>()`, persistent inspector helpers, input helpers, 2D movement helpers, and audio/sprite facades.

For the full story, see:
- `docs/Scripting.md`
- `docs/moducpp/README.md`

#### How script builds stay fast
Everything a build produces lives under the project's `outDir` (`Library/CompiledScripts` by default) and is reused until one of its inputs changes:
- **Transpile cache** (`<script>.transpile.cache`): an unchanged `.moducpp` reuses its last transpile. The key covers the source text, the engine build, the loaded language packs and every file lookup the output depended on.
- **Up-to-date check**: each object is rebuilt only when its compiler-written dependency list (`.d`), its compile command or the compiler version changes. A link-only change (say, a new link library) relinks without recompiling. Saving a script without changing it runs no compiler, and neither does an edit that leaves the generated C++ the same.
- **Header tracking**: while auto-compile is on, editing a header inside the project (one your scripts `#include`) rebuilds exactly the scripts that include it. Engine/SDK headers are left alone while the editor runs; the ABI stamp handles them when the engine is rebuilt.
- **Shared precompiled header** (Linux/GCC, `.pch/`): the engine headers every script starts with are parsed once per project and reused by every script compile, which more than halves the time for a typical script. It is built in the background when a project opens and rebuilt automatically when those headers or the build flags change. The object code is identical with or without it.
- **Parallel builds** use one worker per free core, capped by the RAM free when the batch starts, and the largest scripts start first. Exports build their scripts in parallel too.

Entering Play Mode never invokes the compiler or linker: scripts already built against the current engine, flags and sources are loaded as they are.

To rule a build accelerator out while chasing a toolchain problem, set `MODULARITY_SCRIPT_PCH=0`, `MODULARITY_SCRIPT_TRANSPILE_CACHE=0` or `MODULARITY_SCRIPT_FAST_LINKER=0` (lld/mold instead of GNU ld) before launching the editor. "Reload Script Domain" with clearing wipes `outDir`, caches included.

### Managed C# scripting (experimental)
Modularity can also host managed C# scripts through Mono, via the `ModuCPP` managed bridge. This path is experimental and still evolving, so treat it as a preview.
- Managed project files live under `Scripts/Managed` (separate from the `Assets/Scripts` folder native scripts use).
- Scripts can reach object/transform, physics, animation, UI, sprite, audio, settings, and inspector helpers through `ModuCPP.Context`.

For setup and caveats, see `docs/Scripting.md`.

### Shipped scripting examples
The repo ships real example systems that are handy to learn from (and worth showing off in public docs):
- Dialogue runtime with localization, typewriter timing, audio, and text effects
- Interactable objects with proximity checks, keypress interaction, selection-state toggles, and dialogue handoff
- Main menu controller with configurable cursor movement, sounds, and menu actions
- Top-down 2D movement with optional Rigidbody2D driving, directional sprite clips, sprinting, and footsteps
- A standalone 3D movement controller with configurable locomotion/grounding tuning
- Timed object enable/disable behavior, scripted editor windows, and animation tooling

## 10) Physics
### 3D (Jolt by default, PhysX optional)
3D physics goes through a pluggable backend (`IPhysicsBackend`), so the engine isn't tied to one physics library. Jolt is the default and ships on by default; PhysX is available as an option (`MODULARITY_ENABLE_PHYSX`), and if you ask for a backend that wasn't compiled in, the engine falls back to the other one instead of dying. You pick the backend per project. Either way the system:
- Creates rigid bodies/colliders on play start.
- Steps the simulation during play/spec modes.
- Supports raycasts and force/impulse APIs.

### 2D
There's also a simple built-in 2D simulation for UI and 2D gameplay:
- Rigidbody2D movement and damping
- 2D colliders
- Camera follow and parallax layers

## 11) Audio
Audio runs through `AudioSystem` (miniaudio):
- Spatialized sources with rolloff settings.
- Play/stop/loop controls.
- Preview playback right from the editor.
- Reverb zones that blend based on where the listener is.

### Reverb Zones
A Reverb Zone runs in one of two modes, chosen by its **Legacy Reverb Zone** checkbox.

**Environmental (default for new zones).** Every audible zone gets one shared reverb processor
(`src/AudioEnvironmentReverb.*`). Up to 4 zones are audible at once. Each eligible AudioSource
taps its already-spatialised output into a mono send. That send feeds the zones the *source* is
in, scaled by the source's **Reverb Zone Mix**. The dry sound is not changed, so it keeps its
position, pan and attenuation. Each processor produces decorrelated stereo with pre-delay,
early reflections, input diffusion and an 8-line feedback delay network (FDN) with damping per
frequency band. The reverb surrounds the listener instead of coming from the source, and its
tail keeps ringing after the source stops or is destroyed.
- Parameters use real units: Room Size (m), Decay Time (RT60, s), Pre-Delay (ms), levels in dB,
  and damping, density, diffusion and width in %. The wet signal is normalised, so changing
  Room Size or Decay Time does not change loudness. Changes are smoothed while playing.
- The send follows half the direct sound's distance rolloff in dB, so distant sources sound
  more reverberant than near ones.
- Sources excluded from environmental reverb: fully 2D sources (Spatial Blend 0, such as music
  and ambience beds), UI sources, sources with Bypass Reverb Zones set, and generic
  `playOneShot` calls with no object. A source outside every zone feeds the listener's current
  zone instead.
- Overlapping zones are ordered by Priority, then the smaller zone, then the lower object id.
  Their weights are combined in that order (front-to-back), so overlaps never add up louder.
  The listener cross-fades between zones over each zone's Transition Time.
  **Exterior Bleed** and **Exterior Distance** let a zone be heard, and excited by sources,
  from just outside it, for example through an open doorway.
- Presets: Small Room, Medium Room, Large Room, Hallway, Large Hall, Cathedral, Cave,
  Underground Tunnel, Outdoor Space, Custom. Choosing a preset writes values once. Scenes
  never re-apply a preset when they load.

**Legacy.** This is the original Reverb Zone. One reverb is chosen from the listener's position
and applied to the whole mix, using the original Room, Reflections and Reverb parameters.
Scenes saved before environmental reverb existed have no `reverbFormat` key. They load with
Legacy turned on, so they sound the same as before. Each mode keeps its own parameters, so
switching between them never overwrites the other mode's settings.

## 12) Animation
Two ways to animate:
- **Keyframe animation** on the transform (position/rotation/scale).
- **Skeletal animation** for imported skinned meshes, with optional GPU skinning.

### Animation window
Open it from **Workflow > Animation**, or switch to the Animation workspace.
1. Select the object to animate and press **Set Root**.
2. In the **Clip Manager** tab, create or load a `.moduanimate` clip.
3. Turn on **Record**, move the time cursor and change the object. Every change is keyed for you. **Bind Hierarchy** adds position, rotation and scale tracks for the root and all its children, and **Key All** keys every track at the current time.
4. Adjust the keys in the **Dopesheet** or **Curves** tab, then press **Save**. The toolbar shows `*unsaved` until you do.

## 13) Editor and Workflow
### Core editor areas
The editor is built on Dear ImGui + ModuGuizmo (with an ImGuizmo-compatible API). A typical session moves through:
- **Launcher**: create or open a project.
- **Hierarchy**: the scene's object list and parent/child relationships.
- **Inspector**: edit components and run script inspectors.
- **File Browser**: browse assets and run context actions (compile scripts, import models, etc.).
- **Viewport**: edit the scene directly, with gizmos for moving/rotating/scaling.

### Play, Spec, Test
The engine keeps "editing" and "running" cleanly separated:
- Scripts only run in Play/Spec/Test, so they never cause side effects while you're just editing.
- 3D physics simulates when playing or in spec mode.
  - The 2D simulation can run in play/spec/test.

### Script compilation
Inside the editor, you can compile scripts from:
- The file browser context menu
- The script component menu in the inspector

### Version Control
**Tools > Version Control** backs a project up with Git, without a terminal. Git has to be installed on the computer.
- **First time**: press **Set Up Version Control**. The server address (an empty repository on GitHub, GitLab or your own server) is optional and can be added later.
- **Pending Changes**: tick the files, describe the change and press **Check In Changes**. With a server connected this also uploads it. **Undo** puts ticked files back to their last check-in.
- **Incoming Changes**: get check-ins made on other computers. If a file changed on both sides, you choose which version to keep.
- **Changesets** lists the history, **Branches** creates and switches branches, and **Settings** holds the server address and your name.

To open the project on another computer, use **Clone from Git...** in the launcher.

### Modularity Doctor
**Tools > Modularity Doctor** checks the open project for common problems: missing project files, build scenes that no longer exist, missing assets in the open scene, script and build settings, packages without their files, and the Android SDK and NDK when the build targets Android.

Each check is marked Pass, Info, Warning or Error. Select one to see the details and, where there is one, a suggested fix. **Run All** repeats the checks after you change something. The Doctor only reports asset and project problems; it does not repair them.

## 14) Packages (Script Dependencies)
The package manager handles script build dependencies, kind of like a tiny package registry baked into the editor:
- Registry-based, with built-in and optional external packages.
- Installed packages contribute include directories, defines, and link libraries.
- The per-project manifest lives in `packages.modu`.

### ModuPAK Manager
Open it from **Packages > ModuPAK Manager** to browse and install packages. The tabs filter the list: **All Packages**, **In Project**, **Global**, **Updates** and **Incompatible**.
- **Unpack ModuPAK** adds the selected package to the open project, **Remove ModuPAK** takes it out, and an update button appears when a newer version is available.
- **Install Globally** keeps a copy in the package store on your computer.

To share your own assets, use **Packages > Export Into ModuPAK...**. **Import ModuPAK...** brings a `.modupak` file into another project and lets you pick which files to import.

## 15) Engine Loop (High Level)
From `Engine::run`, the core flow each frame is:
1. Poll events and check for project/scene loads.
2. Update viewport focus and camera controls.
3. Update scripts (Play/Spec/Test only).
4. Update the player controller + 2D physics + camera follow.
5. Update animations and world transforms.
6. Step the active 3D physics backend if it's enabled and running.
7. Render the editor and game views.

This ordering is what keeps your edit-time changes isolated from the running simulation.

## 16) Extending the Engine
Common places to hook in your own stuff:
- Add new components in `SceneObject.h` + serialization in `ProjectManager.cpp`.
- Add new rendering features in `Rendering.*`.
- Add new script APIs in `ScriptRuntime.*`, and managed bindings in `ManagedBindings.*`.
- Add custom editor windows via script exports.

## 17) References in This Repo
- `docs/Scripting.md`: full scripting guide and API details.
- `docs/ModuCPP_Language_Reference.md`: the ModuCPP language reference.
- `docs/Build.md`: build flags, CPU/ISA targets, and release packaging.
- `src/Engine.*`: main loop and editor control.
- `src/SceneObject.h`: component definitions.
- `src/Rendering.*`: renderer and post-processing.
- `src/PhysicsSystem.*`: the engine-facing physics layer (backends live in `JoltPhysicsBackend.*`, PhysX, and `PhysicsBackendFactory.*`).
- `src/AudioSystem.*`: audio playback and reverb.
- `src/ProjectManager.*`: project + scene serialization.
