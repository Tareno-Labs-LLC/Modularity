# ModuCPP Language Reference
This file summarizes the ModuCPP surface currently implemented by the engine transpiler and script APIs. It is intended as source data for VS Code syntax highlighting, completions, and snippets.

## Source Files
- ModuCPP scripts use `.moducpp`.
- A file is automatically treated as a ModuCPP Script if it contains a high-level class declaration like `public class Name : ModuNode`.
- A Script-facing member access should use `.`, not `->`, where the ModuCPP surface supports it.

## Modularity Package Types
By Default, ModuCPP uses `add 'PackageName';` at the top of scripts.
In Short: The transpiler lowers these to C++ includes.
ModuCPP PackageTypes        | Generated includes
`add ModuCPP;`              | `#include "ModuCPPScriptApi.h"`
`add ModuEngine;`           | `#include "ModuEngineScriptApi.h"`
`add ModuInput;`            | `#include "ModuInputScriptApi.h"`
`add RMeshBuilder;`         | `#include "RMeshBuilderScriptApi.h"`
`add ModuCPP.Experimental;` | `#include "ModuCPPExperimentalScriptApi.h"`

## Declaration Keywords
These are ModuCPP-specific or required by the high-level script form:
```text
add
public
private
class
enum
SubScript
inspector
to
then
ref
each
state
```

ModuCPP also passes through normal C++ syntax after lowering,
For example: VS Code grammar also includes C++ keywords such as `if`, `else`, `for`, `while`, `return`, `static`, `const`, `auto`, `struct`, `namespace`, `using`, `switch`, `case`, `break`, `continue`, `true`, `false`, `ctx`, and `nullptr`.

## Syntax Languages
Every keyword above has an English spelling and, optionally, localized spellings. A syntax language is a dictionary, not a dialect: the lexer maps localized spellings onto the canonical (English) tokens before the parser runs, so all supported languages compile to the same AST and the same generated C++.
```text
Language Dictionary -> Lexer -> Canonical Tokens -> Parser -> AST -> C++ Backend
```
Only language keywords and officially localized built-in API aliases are translated. User classes, fields, methods, namespaces, assets and project identifiers are never renamed, and comments, string literals and preprocessor lines are left untouched.

German is the first supported alternative. These two scripts are the same script:
```moducpp
add ModuCPP;
public class PlayerMovement : ModuNode {
    void TickUpdate() { if (true) return; }
}
```
```moducpp
Nutze ModuCPP;
öffentlich klasse PlayerMovement : ModuNode {
    Nichts Tick() { Wenn (true) Zurück; }
}
```
Core German keyword mappings:
```text
Nutze        -> add
öffentlich   -> public
privat       -> private
klasse       -> class
Nichts       -> void
Wenn         -> if
sonst        -> else
Zurück       -> return
dann         -> then
zu           -> to
für          -> each
Beginnen     -> Begin
Tick         -> TickUpdate
```
Built-in API aliases (matched only after `.`, `::` or `->`): `Starten` -> `Start`, `Bereit` -> `Ready`, `Zustand` -> `state`, `Länge` -> `Length`, `IstLeer` -> `IsEmpty`.

The source language is detected per file, so localized scripts compile in any project without configuration. The project's authoring language and import translation behavior live in Project Settings > Language Manager. Full dictionary, architecture and instructions for registering another language: `docs/moducpp/manual/syntax-languages.md`.

## Default Script Layout
High-level script classes must derive from `ModuNode`, `ModuBehaviour` is deprecated as of V6.8
Supported declaration form:
```moducpp
public class MyScript : ModuNode {}
```

## Primitive And Alias Types
The transpiler maps these script-facing aliases:
ModuCPP type   | C++ type
`string`       | `std::string`
`vec2`         | `glm::vec2`
`Vector2`      | `glm::vec2`
`vec3`         | `glm::vec3`
`Vector3`      | `glm::vec3`
`SceneObj`     | `SceneObject`
`SceneObject`  | `SceneObject`
`SceneObj*`    | `SceneObject*`
`SceneObject*` | `SceneObject*`
`List<T>`      | `std::vector<T>`
`T[]`          | `std::vector<T>`
`T[N]`         | `std::array<T, N>`
`T[R][C]`      | `std::array<std::array<T, C>, R>`

Inspector-backed primitive fields support:
```text
float
int
bool
vec3
Vector3
string
SceneObject[]
SceneObj[]
List<SceneObject*>
DialoguePort::DialogueLine[]
```

## Inspector Attributes
Attributes are written before a field declaration.
Attribute            | Arguments            | Notes
`[Header(title)]`    | one title expression | Emits inspector heading and separator.
`[Slider(min, max)]` | two expressions      | Works on `float`, `int`, and `vec3`.
`[ObjectRef]`        | none                 | Treats a `string` field as an object reference picker.
`[ObjectList]`       | none                 | Treats a string/object array as an object reference list.
`[DialogueLines]`    | none                 | Treats a field as dialogue line data.
`[ClipGridPair]`     | none                 | Requires an `int[4]` field followed by an `int[4][4]` field.
`[Separator]`        | none                 | Emits an inspector separator before the field.
`[SoundSet(label)]`  | one label expression | Requires a string array.
`@range(min, max)`   | two expressions      | Adds range metadata for auto inspector numeric fields.
`@step(value)`       | one expression       | Adds drag step metadata for auto inspector numeric fields.

Example:
```moducpp
[Header("Movement")]
[Slider(0.0f, 20.0f)] public float speed = 4.0f;
[ObjectRef] public string targetRef;
private vec3 velocity = vec3(0.0f);
```

### V7 Inspector Attributes
Attribute                     | Notes
`[Range(min, max)]`           | Alias of `[Slider]`. On `vec3` the limits apply to each axis. Inspector-only, never clamps runtime writes.
`[Min(value)]`                | `float`/`int`. Clamps what the Inspector writes.
`[Tooltip(text)]`             | Hover text for the field.
`[Tab(name)]`                 | Starts an Inspector tab holding this field and every following field (until the next `[Tab]`). `[Header]` stays a section inside the tab.
`[Expose]`                    | Shows (and serializes) a `private` field without making it public.
`[Hide]`                      | Hides a `public` field from the Inspector; it is still serialized and public to code.
`[ReadOnly]`                  | Shows a live runtime value, greyed out. ReadOnly fields are runtime state and are **not** serialized.
`[SoundSet(label, tags...)]`  | Extra arguments are the collision tags this set answers to in `SoundSets.ChooseForTag(tag)` (default: the label).
`[FallbackSoundSet(field)]`   | If this set is empty, `ChooseForTag` falls back to `field`.
`[DefaultSoundSet]`           | The set `ChooseForTag` uses when no tag matches.

Method attribute: `[Button("Label")]` on a parameterless `void` method draws an Inspector button that runs it.

Field types the Inspector understands without `[ObjectRef]`: `SceneObj` (scene object slot), `AudioSource` (slot that only accepts objects with an Audio Source), `SceneObj[]` / `AudioSource[]` (reference lists), `Scene`, `AudioClip` (asset slots storing a project-relative path), `ModuOBJ` (takes either a SceneOBJ from the Hierarchy, stored as `Object.ID-N`, or a packaged `.moduobj` from the Project, stored as its path), `public enum` types (combo box). Inside methods a `SceneObj`/`AudioSource` field is a live handle: `door.state(true)`, `door.position.y += 1`, `sound.Play()`, while still converting to its stored ref string for older helpers.

## Lifecycle Methods
These method names are recognized by the transpiler/runtime. `ScriptContext& ctx` is auto-injected when omitted. `float dt` is auto-injected for runtime tick-style hooks where supported.
```text
Begin
TickUpdate            // fixed tick: dt = 1 / Tick Rate (Project Settings > Player Config > Script Timing)
Update                // once per rendered frame: dt = frame time
Spec
TestEditor
RenderEditorWindow
ExitRenderEditorWindow
Script_OnInspector (though, most of the time, this isn't needed.)
```

Common signatures:
```moducpp
void Begin()
void TickUpdate()
void TickUpdate(float dt)
void TickUpdate(ScriptContext& ctx, float dt)
void RenderEditorWindow(ScriptContext& ctx)
void ExitRenderEditorWindow(ScriptContext& ctx)
void Script_OnInspector()
void Script_OnInspector(ScriptContext& ctx)
```
`MODU_obj` (aka: SceneOBJ) is also accepted as a parameter alias and lowers to `ScriptContext& ctx`.

## Expression-Bodied Methods
Methods may use `to` for expression-bodied syntax:
```moducpp
bool IsReady() to timer.Ready;
int ClampFrame(int frame) to Math.Clamp(frame, 0, 3);
```
For non-`void` methods, the transpiler emits `return <expression>;`. For `void`, it emits `<expression>;`.
`to` also takes a braced block (`void Reset() to { a = 0; b = 0; }`) or an explicit `return`.
Inside method bodies `to` right after a closing parenthesis means `then`: `if (door) to door.state(true);`.
`dt` is available in every method; helpers without a `dt` parameter read the current frame's delta.

## V7 Class-Scope Events
Declared at class scope like methods. They register once after `Begin()` and are dispatched once per tick, after `TickUpdate()`, in declaration order. None of them block a frame.
```moducpp
After(3.0f)        { door.state(true); }          // once, 3 s after Begin (0 = next tick)
Every(8.0f)        { ambience.Play(); }           // repeats; missed intervals coalesce into one run
When(alarmActive) to alarm.Play();                // once per false -> true transition (true at start fires)
While(charging)    { charge += rate * dt; }       // every tick the condition holds
Until(chargeDone)  { charge += rate * dt; }       // every tick until the condition is first true, then never again
```
Delay/interval expressions are sampled at registration. `Every` needs a positive interval (an error is logged otherwise).

## Timer
`private Timer cooldown;` - a typed countdown (any name). Generated code ticks every Timer field before `TickUpdate()`.
`Start(seconds)`, `Restart()`, `Pause()`, `Resume()`, `Stop()`; fields `Ready` (stays true until restarted/stopped), `Running`, `Remaining`, `Progress` (0..1). Timers are runtime state (not serialized, reset on play).

## V7 each Forms
```moducpp
each objects.state(true);                          // any method, per item
each sounds.Stop();
each objects { position = (0, 0, 0); state(true); } // implicit item members
each (item in objects) { item.position += offset; }
each (item in objects where item.position.y > 0) to item.state(false);
each (lights where position.y < 2) to state(false);
```
Every form skips unassigned/destroyed references and iterates in list order.

## Other V7 Statements
- `x = (a, b, c);` and `public vec3 v = (0, 1, 0);` build a `vec2`/`vec3`/`vec4` (2-4 items).
- `ApplyFields { speed = 2, jump = 4; drag = 0.1f; }` assigns several class fields in source order (only class fields are allowed).
- `Editor Inspector() { Button("Move") to MoveObject(); }` appends custom Inspector statements after the automatic fields.
- `public class X : ModuEditor`, or a file wrapped in `#if MODU_EDITOR ... #endif`, is editor-only: method bodies compile out of runtime-only builds.
- `ctx.PhysicsPose()`, `ctx.PhysicsPose(obj)`, `ctx.RigidbodyVelocity()`, `ctx.RigidbodyAngularVelocity()`, `ctx.ClearRigidbodyVelocity()`, `ctx.IgnoreCollisionWith(obj)`, `ctx.TeleportRigidbodyAround(pivot, degrees)`.
- `Math.RotateY`, `ExpApproach`, `ClampMagnitude`, `ProjectOnPlane`, `RemoveInwardComponent`, `DampAlongSurface`, `EnsureDirectionalSpeed`, `SpringVelocity`, `AngularSpringVelocity`; `RollingAverage<T>`, `ContactSet`, `MotionHistory`, `Project.LibraryPath(file)`, `InputXR.Controller(isLeft)`, `obj.Rigidbody.Speed = Locked / Unlocked`.

## V7 Declarations And Types
**`then` and `to` are optional.** `if (ready) Fire();`, `When(step == 2) count += 1;`, `int Double(int v) return v * 2;` and `float Half(float v) v * 0.5f;` all work without them. The old spelling still compiles. A one-line body can also be a whole statement: `void Mark(string text) if (!text.IsEmpty()) AddLog(text);`.

**Grouped fields.** One declaration can hold several names, each with its own default: `public float speed = 4, drag = 0.5f, jump;`. Attributes on the line apply to every name, so give a field its own line when only that field needs `[Label]` or `[Header]`. Fields without a default start at zero, `false`, empty or null. The setting keys are the same as for one field per line.

**`[Label("Text")]`** sets the name the Inspector shows.

**`new` never allocates for value types.** `new ContactSet(16)`, `new float[3]` and `new Loadout()` build a value in place. Use it for ModuCPP types, `SubScript`s, fixed arrays and collections.

**`Vec2`, `Vec3`, `Vec4`** are the same types as `vec3`/`Vector3` and add `Vec3.Zero`, `One`, `Up`, `Down`, `Left`, `Right`, `Forward` and `Back`.

**`out` parameters** return extra values. Write `out` at the declaration and at the call:
```moducpp
bool FindWeight(int key, out float weight) return weights.TryGetValue(key, out weight);
```

**Text.** `Contains`, `StartsWith`, `EndsWith`, `IndexOf` (-1 when missing), `Replace`, `Trim`, `ToLower`, `ToUpper` and `IsEmpty` work on any `string` and can be chained. Build messages with `TextR(value)`, `IntR(value)` or `FloatR(value, decimals)`. `"Lives: " + 3` with a bare number is C++ pointer arithmetic, not text.

### Dictionary(Key, Value)
```moducpp
private Dictionary(string, SoundSet[]) surfaces;

void Begin() {
    surfaces = new Dictionary(string, SoundSet[]) {
        { "Stone", stone },
        { "Concrete", stone },   // two tags, one set, nothing copied
        { "Grass", grass }
    };
}
SoundSet[] sounds = surfaces.GetOrDefault(other.Tag, untagged);
```
`dict[key]` reads, or inserts a default when the key is missing. `GetOrDefault(key, fallback)`, `TryGetValue(key, out value)` and `ContainsKey(key)` never insert. `Add` keeps an existing value and `Set` replaces it. Also available: `Remove`, `Clear`, `Count` and `for (auto& pair : dict)` with `pair.Key` and `pair.Value`. Keys can be `string`, numbers or enums. Dictionaries are runtime state: fill them in `Begin()`, because they are not serialized.

### SoundSet[N], AudioClip, AudioSource
```moducpp
[Label("Stone / Concrete")] public SoundSet[4] stone;
public SoundSet[4] grass, metal;
public AudioClip land;
public AudioSource speaker;
```
- A `SoundSet[N]` field shows N clip slots and saves them as `stone0`, `stone1`, and so on. Those are the keys `[SoundSet] string[N]` used, so assigned sounds carry over.
- `SoundSet[] sounds = stone;` refers to the field's set without copying it. If the owner is destroyed the reference reads as an empty set.
- `HasAnyClip()`, `RandomNonEmpty()` (each filled slot is equally likely, null when none is filled), `SameReference(other)`, `Count()` and `sounds[i]`.
- `AudioClip` compares with `null` and gives its asset path as `clip.AssetPath`. `AudioSource` plays with `Play()`, `Stop()` and `PlayOneShot(clip, volume)`.

### Objects, collisions and physics
- `Object` is the object the script is on. `Object`, `SceneObj` fields and `Col` share `Id`, `Name`, `Tag`, `Enabled`, `Position`, `Rotation` and `Transform.Position`. The lowercase names still work.
- Compare references with `null`: `if (door != null) door.State(false);`. A reference to a destroyed object reads as `null`, including inside dictionaries and private fields. On a public `SceneObj` field, `if (door)` in a method only asks whether a reference is assigned, so prefer `!= null` before reading its members.
- `OnCollisionEnter/Hold/Exit(Col other)` are the same events as `OnCollideEnter/Hold/Exit`. A class that declares both names for one event does not compile.
- `Physics.Pose.Position` and `Physics.Pose.Rotation` read the rigidbody, or the transform when there is none. `Physics.GetContactNormal(out normal)` returns false without a contact. `Math.Dot(a, b)` works on `Vec2` and `Vec3`.

- `other.SurfaceTag` in a collision hook is the tag of the material that was touched. A model can have a tag under each material slot (Concrete, Glass, ...); a slot without one, and any object with a single material, gives the object's `Tag`. `other.Tag` always stays the object's own tag, so checks such as `other.Tag == "Player"` keep working.
```moducpp
void OnCollideEnter(Col other) {
    contacts.TryAdd(other.Id, other.SurfaceTag);           // LastTag follows when the contact slides
    AudioClip clip = surfaces.GetOrDefault(other.SurfaceTag, stone).RandomNonEmpty();
}
string floor = obj.Physics.SurfaceTag(Vec3.Down, 1.5f);    // tag of the surface a ray hits, "" for none
string tag = Physics.SurfaceTag(hitObjectId, hitPoint);    // for a hit you already have
```

### Modu.Platform and adjust
`Modu.Platform` describes the running device: `Id` (`Modu.AndroidXR` = 0, `Modu.PCVR` = 1), `Headset`, `Controller`, `InteractionProfile`, `HapticScale`, `SupportsHaptics`, `SupportsHapticFrequency` and `Revision`. `Id` only says where the game runs: a Quest streaming from a PC is `PCVR` with a Touch controller. The engine detects devices when the headset or controller binding changes, so reading these costs nothing extra.

`adjust(Context, Value)` applies the device's calibration. Tune a haptic gain on a Valve Index and use `adjust(Modu.Platform, HapticGain)`; other controllers are scaled to feel the same. `Modu.Platform` uses the first bound hand, so pass the controller itself, `adjust(controller, HapticGain)`, when the hands may differ. If a component still has the old `indexHapticGain` and `questHapticGain` settings, `HapticGain` keeps honouring them.

### Surface haptics
`add ModuEngine;` includes `SCLHaptics` and `SCLSoundEnvelopes`, so `SCLSurfaceHaptics.h` is no longer needed. A script that still includes its own copy uses that copy.
```moducpp
XRController controller = InputXR.Controller(leftHand);
SCLHaptics.Pulse pulse = pattern.tick(dt, touching, slideSpeed, amplitude, duration, mix,
                                      controller, adjust(Modu.Platform, HapticGain));
controller.HapticPulse(pulse.amplitude, pulse.duration, pulse.frequency);
```
`HapticPulse` does nothing without a session, on an untracked controller, or for a pulse whose amplitude or duration is not a positive number. Passing the controller to `tick` also resets the pattern when tracking is lost.

### Things to know
- `TickUpdate()` is not called when `dt` is zero, negative or not a number, so the `if (dt <= 0) return;` guard is no longer needed.
- Private fields go back to their defaults when play mode starts, before `Begin()`. Only set them there when the start value is not the default.
- Public lists are read back from the Inspector in every method. Resizing or editing one in a helper does not reach the next method unless you save it, so check the index where you use it.
- `each list.state(b)` also switches the objects' colliders. `SetObjectsEnabledState(ctx, list, b)` and `obj.State(b)` only change `enabled`.

## Inspector DSL
A class can define an `inspector { ... }` block instead of writing `Script_OnInspector`. Statements end with `;`. Containers use braces.

### Inspector Statements
```text
Config(Type, varName)
AutoSave(configVar)
Save(configVar)
Header(title)
Run(expression)
Separator()
Toggle(value)
Toggle(label, value)
Slider(value, min, max)
Slider(label, value, min, max)
Number(value)
Number(label, value)
String(value)
String(label, value)
ObjectRef(value)
ObjectRef(label, value)
AudioClip(value)
AudioClip(label, value)
ObjectList(value)
ObjectList(label, value)
Enum(value)
Enum(label, value)
DialogueLines(lines)
DialogueLines(label, lines)
AutoFields(fieldA, fieldB, ...)
InteractionOptions(options)
InteractionOptions(label, options)
MenuActions(menuItemRefs, actions)
MenuActions(label, menuItemRefs, actions)
RuntimeDialogueStatus()
RuntimeInteractableStatus()
RuntimeMenuStatus()
TextEffectFlags(effect)
TextEffectFlags(label, effect)
ClipGrid(idleClips, walkClips)
SoundSet(label, sounds)
```

### Inspector Containers
```text
Tabs           { ... }
Tab(title)     { ... }
Section(title) { ... }
Group          { ... }
Group(title)   { ... }
Foldout(title) { ... }
```

Example:
```moducpp
inspector {
    Section("Movement") {
        AutoFields(speed, acceleration);
        ObjectRef("Target", targetRef);
    }
}
```

## Surface Syntax Rewrites
The transpiler rewrites these convenience forms:
ModuCPP form                 | Lowered form
`Math.Max(a, b)`             | `Math::Max(a, b)`
`Math.Min(a, b)`             | `Math::Min(a, b)`
`Math.Clamp(v, min, max)`    | `Math::Clamp(v, min, max)`
`Math.Abs(v)`                | `Math::Abs(v)`
`SomeEnum.Value`             | `SomeEnum::Value` (when both names start uppercase)
`ConsoleMessageType.Warning` | `ConsoleMessageType::Warning`
`Vector2`                    | `glm::vec2`
`Vector3`                    | `glm::vec3`
`string`                     | `std::string`
`value.Length()`             | `glm::length(value)`
`a.Dot(b)`                   | `glm::dot(a, b)`
`value.IsEmpty()`            | `value.empty()`
`timer.Start(interval)`      | `::ModuCPP::StartTimer(timer, interval)`
`timer.Ready`                | `::ModuCPP::TimerReady(timer)`
`timer.Ready(interval)`      | `::ModuCPP::TimerReady(timer, interval)`
`time.deltaTime`             | `::ModuCPP::time.deltaTime`
`ModuEngine.FPS`             | `::ModuCPP::ModuEngine.FPS`

### Angle Bracket Escapes
If you can't (or would rather not) type `<` and `>`, write `[/L]` and `[/R]` instead.
The transpiler swaps them back before anything else runs, so they work anywhere a
real angle bracket would: generic types, comparisons, shifts, even raw `#include`s in
a `ctx` block.
Escape  | Lowered form
`[/L]`  | `<`
`[/R]`  | `>`
```moducpp
public List[/L]SceneObj*[/R] targets;   // -> List<SceneObj*>
if (count [/L] max) { ... }              // -> if (count < max)
```
The slash is what makes this safe: `[/L]` can never be a valid array subscript or
`[Attribute]`, so it never collides with normal code. The swap is skipped inside
string and character literals and comments, so `"[/L]"` stays literal text.

## Object List Syntax
For persisted object-list fields, this convenience statement is supported:
```moducpp
each selectedStateEnable.state(true);
each selectedStateDisable.state(false);
```
It resolves every object reference in the list and sets enabled state.

## IEnum Helpers
Lightweight coroutine-style helpers are macro-backed:
```text
IEnum
IEnum_Start(fn)
IEnum_Stop(fn)
IEnum_Ensure(fn)
```

Runtime methods:
```text
ctx.StartIEnum(fn)
ctx.StopIEnum(fn)
ctx.EnsureIEnum(fn)
ctx.IsIEnumRunning(fn)
ctx.StopAllIEnums()
```

## ModuCPP Core API
Available from `add ModuCPP;`.
### Aliases
```text
ModuCPP::vec2
ModuCPP::vec3
ModuCPP::Vector2
ModuCPP::Vector3
ModuCPP::string
```
### Math
```text
Math.Max(a, b)
Math.Min(a, b)
Math.Clamp(value, minValue, maxValue)
Math.Abs(value)
```
### Conversion Helpers
```text
IntRD(value)
IntR(value)
IntRU(value)
```
### Script State Helpers
```text
ctx()
ctxPtr()
Config<T>()
State<T>()
BindSetting(key, value)
BindArray(ctx, keyPrefix, values)
BindArray(keyPrefix, values)
BindArray2D(ctx, keyPrefix, values)
BindArray2D(keyPrefix, values)
SerializeSubScript(value)
DeserializeSubScript<T>(encoded)
SerializeSubScriptArray(values)
DeserializeSubScriptArray<T>(encoded)
EditSubScript(label, value)
EditSubScriptArray(label, values)
StartTimer(timerValue, interval)
TimerReady(timerValue)
TimerReady(timerValue, interval)
```

### Generated Prelude
Lifecycle functions get this prelude through `MODU_SCRIPT(ctx)`:
```text
MODU_SCRIPT(ctx)
obj
```
`obj` is an `ObjectFacade` for `ctx.object`. It supports bool checks, pointer-style access, and `obj.UILabel = "text";`.

## ModuEngine API
Available from `add ModuEngine;`.
```text
GetProjectGravityScale()
SetProjectGravityScale(scale)
EditFloat(label, value, speed, minValue, maxValue, format, keyOverride)
EditVec3(label, value, speed, minValue, maxValue, format, keyOverride)
EditBool(label, value, keyOverride)
EditInt(label, value, step, stepFast, keyOverride)
EditString(label, value, capacity, keyOverride, flags, multiline, multilineHeight)
hasRigidbody2D(ctx)
hasRigidbody2D()
getRigidbody2DVelocity(ctx)
getRigidbody2DVelocity()
setRigidbody2DVelocity(ctx, velocity)
setRigidbody2DVelocity(velocity)
moveTowards(current, target, maxDelta)
TryMoveRigidbody2D(ctx, targetVelocity, acceleration, drag, dt, outVelocity)
TryMoveRigidbody2D(targetVelocity, acceleration, drag, dt, outVelocity)
moveRigidbody2D(ctx, targetVelocity, acceleration, drag, dt)
moveRigidbody2D(targetVelocity, acceleration, drag, dt)
movePosition2D(ctx, delta)
movePosition2D(delta)
warnOnce(ctx, alreadyWarned, message, type)
warnOnce(alreadyWarned, message, type)
warnMissingComponentOnce(ctx, alreadyWarned, scriptName, componentName)
warnMissingComponentOnce(alreadyWarned, scriptName, componentName)
hasAudioSource(ctx)
hasAudioSource()
playSound(ctx, clipPath, volumeScale)
playSound(clipPath, volumeScale)
EditClipSelector(label, clipIndex)
EditDirectionalClipGrid(idleClips, walkClips)
EditSoundSet(heading, sounds, itemPrefix)
```

### Facades
```text
audio.HasSource()
audio.PlayOneShot(clipPath, volumeScale)
audio.Play()
audio.Stop()
time.deltaTime
ModuEngine.FPS
sprite.HasClips()
sprite.ClipCount()
sprite.ClipIndex()
sprite.SetClip(clipIndex)
sprite.SetClip(clipName)
sprite.ClipNameAt(clipIndex)
```

## ModuInput API
Available from `add ModuInput;`.
### Key Constants
```text
KEY_W
KEY_A
KEY_S
KEY_D
KEY_E
KEY_UP
KEY_DOWN
KEY_LEFT
KEY_RIGHT
KEY_SHIFT_LEFT
KEY_SHIFT_RIGHT
KEY_SPACE
KEY_ENTER
KEY_KP_ENTER
```

### Input Helpers
```text
KeyDown(ctx, key)
KeyDown(key)
KeyPressed(ctx, key)
KeyPressed(key)
IsRuntimeKeyDown(glfwKey, imguiKey)
IsSubmitDown()
input.WASD()
input.WASDNormalized()
input.sprint()
input.jump()
```
### Touch
Multi-touch + pointer input. On Android these are real fingers; on desktop the
left mouse button is reported as a single touch, so the same code runs in both.
Coordinates are surface pixels with the origin at the top-left.
```text
touch.Count()          // fingers down right now
touch.IsActive()       // anything touching?
touch.Position(index)  // i-th finger position (vec2)
touch.Primary()        // primary finger / mouse (vec2)
touch.Began()          // true the frame the primary touch goes down
touch.Ended()          // true the frame it lifts
touch.Tapped()         // alias for Began()
touch.Drag()           // primary-finger movement since last frame (vec2)
```

## ModuCPP.Experimental API
Available from `add ModuCPP.Experimental;`.
```text
Trim(value)
ParseInt(value, fallback)
ParseFloat(value, fallback)
ParseBool(value, fallback)
GetScriptSetting(script, key, fallback)
SetScriptSetting(script, key, value)
EscapeField(value, delimiter)
UnescapeField(value)
SplitEscaped(value, delimiter)
JoinEscaped(values, delimiter)
DeserializeObjectRefs(encoded)
SerializeObjectRefs(refs)
MakeObjectRef(objectId)
IsAllDigits(value)
ResolveSceneObjectRef(ctx, objectRef)
SetObjectEnabledState(ctx, object, enabled)
SetObjectsEnabledState(ctx, refs, enabled)
GetObjectReferencePosition(ctx, object)
GetCurrentObjectName(ctx, fallback)
TryPlayAnimationClipNamed(ctx, clipName)
ResolveUITextTarget(ctx, objectRef)
SetUITextLabel(ctx, objectRef, label)
SetUITextEffects(ctx, objectRef, effectFlags, animationSpeed, effectIntensity)
SetRigidbody2DSimulated(ctx, objectRef, simulated)
DrawStdStringInput(label, value, capacity, flags, multiline, multilineHeight)
DrawObjectRefInput(ctx, label, objectRef)
IsAudioClipPath(path)
DrawAudioClipInput(label, clipPath, capacity)
DrawObjectRefListEditor(ctx, label, refs)
```

## RMeshBuilder API
`add RMeshBuilder;` is currently reserved. `RMeshBuilderScriptApi.h` includes `ModuCPPScriptApi.h` but does not expose additional script-facing helpers yet.

## ScriptContext API
Scripts generally access this as `ctx`.

### Object Lookup And Object Metadata
```text
ctx.FindObjectByName(name)
ctx.FindObjectById(id)
ctx.ResolveObjectRef(ref)
ctx.IsObjectEnabled()
ctx.SetObjectEnabled(enabled)
ctx.GetLayer()
ctx.SetLayer(layer)
ctx.GetTag()
ctx.SetTag(tag)
ctx.HasTag(tag)
ctx.IsInLayer(layer)
ctx.GetSelectedObjectId()
ctx.MarkDirty()
```

### Transform And Input
```text
ctx.SetPosition(pos)
ctx.SetPosition2D(pos)
ctx.SetRotation(rot)
ctx.SetScale(scale)
ctx.GetPlanarYawPitchVectors(pitchDeg, yawDeg, outForward, outRight)
ctx.GetMoveInputWASD(pitchDeg, yawDeg)
ctx.ApplyMouseLook(pitchDeg, yawDeg, sensitivity, maxDelta, deltaTime, requireMouseButton)
ctx.IsSprintDown()
ctx.IsJumpDown()
ctx.IsKeyDown(glfwKey, imguiKey)
ctx.IsKeyPressed(glfwKey, imguiKey)
ctx.ResolveGround(capsuleHalf, probeExtra, groundSnap, verticalVelocity, ...)
ctx.ApplyVelocity(velocity, deltaTime)
```

### Standalone Movement
```text
ctx.BindStandaloneMovementSettings(settings)
ctx.DrawStandaloneMovementInspector(settings, showDebug)
ctx.TickStandaloneMovement(state, settings, deltaTime, debug)
ScriptContext::StandaloneMovementSettings
ScriptContext::StandaloneMovementState
ScriptContext::StandaloneMovementDebug
```

### UI And Sprite
```text
ctx.IsUIButtonPressed()
ctx.IsUIInteractable()
ctx.SetUIInteractable(interactable)
ctx.GetUISliderValue()
ctx.SetUISliderValue(value)
ctx.SetUISliderRange(minValue, maxValue)
ctx.SetUILabel(label)
ctx.SetUIColor(color)
ctx.SetUISliderStyle(style)
ctx.SetUIButtonStyle(style)
ctx.SetUIStylePreset(name)
ctx.RegisterUIStylePreset(name, style, replace)
ctx.GetUITextScale()
ctx.SetUITextScale(scale)
ctx.SetFPSCap(enabled, cap)
ctx.GetSpriteClipCount()
ctx.GetSpriteClipIndex()
ctx.GetSpriteClipName()
ctx.GetSpriteClipNameAt(index)
ctx.SetSpriteClipIndex(index)
ctx.SetSpriteClipName(name)
ctx.GetSpriteAlpha()
ctx.SetSpriteAlpha(alpha)
ctx.FadeSpriteAlpha(targetAlpha, duration, deltaTime)
ctx.FadeSpriteToClipIndex(clipIndex, fadeOutDuration, fadeInDuration, deltaTime)
ctx.FadeSpriteToClipName(clipName, fadeOutDuration, fadeInDuration, deltaTime)
```

### Physics
```text
ctx.HasRigidbody()
ctx.HasRigidbody2D()
ctx.EnsureCapsuleCollider(height, radius)
ctx.EnsureRigidbody(useGravity, kinematic)
ctx.SetRigidbody2DVelocity(velocity)
ctx.GetRigidbody2DVelocity(outVelocity)
ctx.SetRigidbodyVelocity(velocity)
ctx.GetRigidbodyVelocity(outVelocity)
ctx.AddRigidbodyVelocity(deltaVelocity)
ctx.SetRigidbodyAngularVelocity(velocity)
ctx.GetRigidbodyAngularVelocity(outVelocity)
ctx.AddRigidbodyForce(force)
ctx.AddRigidbodyImpulse(impulse)
ctx.AddRigidbodyTorque(torque)
ctx.AddRigidbodyAngularImpulse(impulse)
ctx.SetRigidbodyYaw(yawDegrees)
ctx.GetProjectGravityScale()
ctx.SetProjectGravityScale(scale)
ctx.RaycastClosest(origin, dir, distance, hitPos, hitNormal, hitDistance)
ctx.RaycastClosestDetailed(origin, dir, distance, hitPos, hitNormal, hitDistance, hitObjectId, hitObjectVelocity, hitStaticFriction, hitDynamicFriction)
ctx.SetRigidbodyRotation(rotDeg)
ctx.TeleportRigidbody(pos, rotDeg)
```

### Audio
```text
ctx.HasAudioSource()
ctx.PlayAudio()
ctx.StopAudio()
ctx.SetAudioLoop(loop)
ctx.SetAudioVolume(volume)
ctx.SetAudioClip(path)
ctx.PlayAudioOneShot(clipPath, volumeScale)
```

### Animation
```text
ctx.HasAnimation()
ctx.PlayAnimation(restart)
ctx.StopAnimation(resetTime)
ctx.PauseAnimation(pause)
ctx.ReverseAnimation(restartIfStopped)
ctx.SetAnimationTime(timeSeconds)
ctx.GetAnimationTime()
ctx.IsAnimationPlaying()
ctx.SetAnimationLoop(loop)
ctx.SetAnimationPlaySpeed(speed)
ctx.SetAnimationPlayOnAwake(playOnAwake)
```

### Blend Shapes
Shape keys / morph targets imported with the model. Names are the ones listed under
**Blend Shapes** in the Renderer component. Weights are percent: `0` is off, `100` is the full
shape, and values outside that range exaggerate or invert it.
```text
obj.BlendShapes["Blink"] = 100;        // write; also += -= *= /=
float open = face.BlendShapes["Talk"]; // read, on any SceneObj
obj.BlendShapes.Count()
obj.BlendShapes.Name(index)
obj.BlendShapes.Get(name)
obj.BlendShapes.Set(name, weight)      // false when the mesh has no such shape

ctx.GetBlendShapeCount()
ctx.GetBlendShapeName(index)
ctx.GetBlendShapeWeight(name)
ctx.SetBlendShapeWeight(name, weight)
ctx.GetObjectBlendShapeCount(objectId)
ctx.GetObjectBlendShapeName(objectId, index)
ctx.GetObjectBlendShapeWeight(objectId, name)
ctx.SetObjectBlendShapeWeight(objectId, name, weight)
```
A mesh with several materials is one object with a material slot each, and a shape moves all of it.
Objects imported before material slots have one object per material; setting a shape on any of them
moves them all, and Tools > Merge Material Objects turns them into one. Setting a weight does not
mark the project dirty.

### Surface Tags
The tag under each material slot of a model (see **Material Slots** in the Renderer component).
```text
ctx.GetSurfaceTag(objectId, worldPoint)            // tag of the material at that point
ctx.GetContactTag(otherObjectId)                   // of the object this one is touching
ctx.GetObjectContactTag(objectId, otherObjectId)   // of otherObjectId, where objectId touches it
```
All three fall back to the object's tag.

### Settings, Files, HTTP, Console
```text
ctx.GetSetting(key, fallback)
ctx.SetSetting(key, value)
ctx.GetSettingBool(key, fallback)
ctx.SetSettingBool(key, value)
ctx.GetSettingFloat(key, fallback)
ctx.SetSettingFloat(key, value)
ctx.GetSettingVec3(key, fallback)
ctx.SetSettingVec3(key, value)
ctx.HttpPost(url, contentType, body, headers)
ctx.StartHttpPost(url, contentType, body, headers, stream)
ctx.PollHttpPost(requestId, outChunk, outDone, outSuccess)
ctx.CancelHttpPost(requestId)
ctx.ReadFileText(path)
ctx.WriteFileText(path, content)
ctx.DeleteFile(path)
ctx.ListFiles(path, recursive, maxEntries)
ctx.SearchFiles(root, query, maxResults)
ctx.GetProgramRootPath()
ctx.GetEngineDocsRootPath()
ctx.SaveProject()
ctx.AddConsoleMessage(message, type)
ctx.AutoSetting(key, value)
ctx.SaveAutoSettings()
```

## Common Enums
```text
ConsoleMessageType.Info
ConsoleMessageType.Warning
ConsoleMessageType.Error
ConsoleMessageType.Success

UISliderStyle.ImGui
UISliderStyle.Fill
UISliderStyle.Circle

UIButtonStyle.ImGui
UIButtonStyle.Outline

UIElementType.None
UIElementType.Canvas
UIElementType.Image
UIElementType.Slider
UIElementType.Button
UIElementType.Text
UIElementType.Sprite2D
```
The transpiler also accepts the C++ scoped enum form, for example `ConsoleMessageType::Warning`.
## The C Backend (Fast Compile Path)
The transpiler has two backends. The classic one lowers your script to C++ against
the full script api. The C backend lowers it to plain C against
`ScriptRuntimeCAPI.h` instead, and it exists for exactly one reason: the C++ path
pulls ~95k preprocessed lines into every script, the C path pulls ~100, so a
script that qualifies compiles in milliseconds instead of seconds. same script,
same behavior, just a faster trip through the compiler.

You do not opt in and you cannot get hurt by it. the transpiler tries C first and
the moment it meets anything it cannot prove it can lower, it silently falls back
to the C++ backend. to see which path a script took, look at the generated file
next to the compiled binaries: `.moducpp.gen.c` means fast path,
`.moducpp.gen.cpp` means classic. `MODUCPP_DISABLE_C_BACKEND=1` turns the whole
thing off if you ever need to rule it out while debugging.

What currently fits through the C path:
```text
public float / int / bool / vec3 fields   ([Header], [Separator], [Slider], [Range], [Step];
                                           read-only in method bodies, same inspector widgets
                                           and saved values as the C++ backend)
public string fields              (passed as call arguments, e.g. AddLog(message); no + or ==)
public SceneObj / [ObjectRef] string fields   (inspector slot only for now, not usable in code)
private float / int / bool / vec3 fields   (per-object state, literal initializers, reset on Stop)
Begin / TickUpdate / Update       (plus pure helper methods without ctx)
Math.*                            (Sin, Cos, Clamp, Lerp, the usual suspects)
vec3 construction and .x/.y/.z    (but NOT vec3 arithmetic like a + b)
obj.Transform.position/rotation/scale   (reads, writes and compound writes)
AddLog(message, Type.X)
a ctx.* subset that maps 1:1 onto Modu_* C calls
```
Anything else, `each` loops, arrays, using object refs in code, string concatenation,
vec3 math, custom inspectors, obj.UI, timers, falls back. `Scripts/Spinny.moducpp`
is the living demo of a script that qualifies.

On desktop a C-lowered script compiles as one tiny unit: the generated `.gen.c` plus a
`.capi.bridge.c` that exports its hooks. The `Modu_*` API it calls is implemented once
in the engine (`src/ScriptRuntimeCAPI.cpp`), so no engine header, ImGui or PCH is
involved. Before that, every C script also compiled a per-script C++ wrapper of about
3 seconds; the on-device Android editor still uses that wrapper.
