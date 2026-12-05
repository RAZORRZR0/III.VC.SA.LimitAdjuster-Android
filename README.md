Open Limit Adjuster for Android
==============================

This fork adds a port to **GTA San Andreas for Android, version 2.11** (classic, `com.rockstargames.gtasa`, arm64-v8a),
in `android/`. It is a native plugin for [Mod Loader for Android](https://github.com/RAZORRZR0/modloader-android).
The PC versions below are unchanged.

### Installing (Android)

Put `libIII.VC.SA.LimitAdjuster.so` in a folder under `modloader/` (for example `modloader/LimitAdjuster/`). At the
first start it writes `III.VC.SA.LimitAdjuster.ini` next to it, which can also be edited in game (Options → Mod Loader →
Mods). Changes apply at the next start. The log is in logcat, tag `OpenLA`.

### What it adjusts (Android)

The pools of `[SALIMITS]`, with the same keys and values as the PC version (`unlimited`, a number, `0`):

| Key | 2.11 | unlimited |
|---|---|---|
| PtrNodeSingle, PtrNodeDouble | 75000, 6000 | 1000000, 200000 |
| Peds, PedIntelligence (one count), Vehicles | 140, 140, 110 | 1000 |
| EntryInfoNode | 500 | 200000 |
| Buildings, Dummys | 14000, 3500 | 32767 |
| Objects | 350 | 20000 |
| ColModel | 10150 | 100000 |
| Task, Event | 500, 200 | 50000, 20000 |
| PointRoute, PatrolRoute, NodeRoute, TaskAllocator, PedAttractors | 64, 32, 64, 16, 64 | 4096 |
| VehicleStructs (vehicle models loaded at once) | 50 | 2000 |
| QuadTreeNodes | 400 | 100000 |
| EnvMapMaterials, EnvMapAtomics, SpecMapMaterials | 4096, 1024, 4096 | 200000, 100000, 200000 |
| VisibleEntityPtrs, VisibleLodPtrs, InvisibleEntityPtrs, VisibleSuperLodPtrs | 1000, 1000, 150, 50 | 20000 |
| AtomicModels, DamageAtomicModels, LodAtomicModels | 14000, 70, 1 | 20000 |
| TimeModels, LodTimeModels, WeaponModels, ClumpModels | 169, 1, 51, 92 | 20000 |
| VehicleModels, PedModels | 212, 278 | 20000 |
| EntityIpl (IPL files with instances; also the collision cache's per-file counts) | 40 (cache: 64) | 4096 |
| TextureStreamRate (how fast full-size textures replace the small ones, x 512000 texels/s) | 1 | 8 (default) |
| TextureStreamTexels (millions of full-size texels kept loaded) | 45 | auto: RAM / 64 bytes, up to 512 |
| MemoryAvailable (streaming memory, MB) | 50 (15 on low-spec devices) | auto: a sixteenth of the RAM, up to 512 |

`MemoryAvailable` also takes a number of MB or a share of the RAM (`25%`); `0` keeps the game's own.

Each pool is created empty (`CPools::Initialise`, `CQuadTreeNode::InitPool`, `CVehicleModelInfo::SetupCommonData`,
`CCustomCarEnvMapPipeline::CreatePipe`); right after that the plugin gives it new storage of the set size, so nothing
moves. Streaming memory is set after `CStreaming::Init2`.

The stock game fills the model stores almost completely (13984 of 14000 objects, all 212 vehicles), so any mod
that adds definitions ran past them. A store stays where it is; once it is full, `CModelInfo::Add*Model` hands out
entries from extra room, each a copy of an untouched entry of the store, and `CModelInfo::ShutDown` also shuts those
down. The store address and entry size are read from each Add function. Model ids stay limited to the game's 20000,
and a new vehicle or ped id needs more than a definition (handling, colours, audio), which this doesn't add.

2.11 has no replays, so Peds and Vehicles need no replay guard as on PC. `CPools::GetPedRef`, `GetVehicleRef` and
`GetObjectRef` give handle -1 to a pointer outside the pool (a script asking for a missing ped), as on PC.

The render lists are fixed arrays the game fills without a bound check. The game's code reaches them only through
their GOT slot, so at load the plugin copies each into a larger array and points the library's relocations at the
copy. The relocations are read from `libGame.so`'s own dynamic section. Only the slots that are used take memory. Pools only grow, and a pool another mod already
changed is left alone. Saves made with more Objects need them again to load.

`EntityIpl`: each IPL file of `gta.dat` and of map mods gets an array of its entities. The game keeps these in a
table of 40 with no bound check; past it, the game overwrites its list of image names and crashes loading the next
model. The five functions that use the table load its address with an `adrp`/`add` pair, found by pattern and pointed
at a larger table. The collision cache also counts each file's entities in a 64-entry array, which
`CColAccel::startCache` allocates. Its allocation size is raised to match.

Collision cache: `cinfo.bin` saves collision and IPL data so later starts load faster. It only fits the map files
that wrote it: after a map mod is added, changed or removed, the game crashes reading it. The plugin keys the cache
on the files of the `modloader` folder and of the game folder's `data/` (name, size, time), in `cinfo.key` next to
the plugin. When the key changes, the game builds the cache again for that start.

Texture streaming: the mobile game loads textures as small mips first and swaps in the full ones at a fixed rate,
keeping a fixed number of full texels. HD texture mods run out of both, so walls, fences and the HUD stay blurry
or keep reloading (pop-in). `TextureStreamRate` scales the rate and `TextureStreamTexels` raises the cap.

Map streaming (Android only, idea from [Proper Streaming](https://www.mixmods.com.br) by Junior_Djjr and Jéssica
Natália, written anew from its documented behaviour):

| Key | Default | Effect |
|---|---|---|
| `PreloadLods` | 1 | Loads all LODs when a game starts or loads, so the far map has no holes (stops at 3/4 of `MemoryAvailable`) |
| `PreloadLodMaxKB` | 100 | LODs this size or bigger are left to the game |
| `PreloadAnims` | 0 | Also loads all IFP animation files |
| `UnloadUnusedAfter` | 60 | Scenery no entity has used for this many seconds is unloaded (min 30, 0 = off) |
| `FreeMemoryAbove` | 95 | Above this % of `MemoryAvailable`, one least used model is unloaded every `FreeMemoryInterval` ms |
| `FreeMemoryInterval` | 120 | See above; twice as often above 98% |
| `MaxRAM` | 0 | Same unloading when the game uses more than this many MB of RAM (0 = off) |

Not ported yet: the other limits (alpha lists, coronas, shadows, lights, effects, water, script space). Their keys are ignored.

Every game address comes from an exported symbol of `libGame.so`. The pool element sizes are those of 2.11, so the
plugin checks the library's build id and leaves any other build alone.

### Building (Android)

Needs the Android NDK (r27), CMake with Ninja, and a built modloader-android checkout:

```sh
ML=/path/to/modloader-android android/build.sh    # android/build/libIII.VC.SA.LimitAdjuster.so
```

Android port by [RAZORRZR0](https://github.com/RAZORRZR0), based on the PC adjuster by ThirteenAG, LINK/2012 and
contributors (MIT, see `LICENSE`).

Open Limit Adjuster
==============================

An open source limit adjuster for Grand Theft Auto III, Vice City and San Andreas.

Every limit is unlimited by default: it grows when the game needs more, and costs nothing until then. Pools are the
exception: `unlimited` allocates their ceiling when they are created. Nothing has to be configured.
`III.VC.SA.LimitAdjuster.ini` only matters to cap a limit; see the comments in it for what each limit is.

`OutsideWorldWaterBlocks = unlimited` follows the game's current view distance, including changes made by
Project2DFX. The sea reaches the visible horizon; its storage grows when needed. A number keeps a fixed count
(III/VC: lines of 256-unit blocks; SA: blocks), and `0` keeps the game's own limit.

`MAINsegmentSize` and `MissionSize` (San Andreas) default to `unlimited`: the selected SCM header and `script.img` determine
storage before the script loads, with a minimum of 1 MiB MAIN and 256 KiB mission space. Numbers fix the sizes in
bytes (rounded to four); `0` retains the game's 200000/69000. In III and Vice City, CLEO already enlarges script space,
so the adjuster leaves it alone there.
Saves from vanilla-size scripts keep the vanilla
layout; saves using larger scripts need the same scripts to reload. Files that exceed a fixed size are rejected before copying.
Custom maps: `ImgArchives` (room for 128 IMG archives; left to Mod Loader when it is installed), `TxdStore` (III up to 4096, VC up to 20000), `ObjectData`
(object.dat physics records) and, in San Andreas, `WaterQuads`/`WaterTris`/`WaterVertices` (water.dat planes) grow as
needed. San Andreas `Peds` and `PedIntelligence` share one count. Replays are turned off while the ped or vehicle pool
is larger than the game's own.
`ScriptSearchLights = unlimited` grows the opcode 06B1 pool when full, within the game's 65535-slot handle range.
A number fixes its size, and `0` keeps the native eight slots. All three names are available through `OpenLA_GetLimit`.
`Explosions = unlimited` grows San Andreas' 16 explosion slots when full, up to 255; a number fixes the count. Mods
that read the explosion array directly find it at the operand of `add esi, aExplosions` (0x736AD1).
`FxMemory = unlimited` gives San Andreas 16 MB for effect definitions instead of 1 MB and keeps the room free
after loading, so effects added or reloaded later (EffectLoader, live editors) fit; a number sets the megabytes.

### Supported games

* GTA III 1.0
* GTA Vice City 1.0
* GTA San Andreas 1.0 US (the HOODLUM and the compact exe)

Other versions are left alone; the log says so.

### Installing

Put `III.VC.SA.LimitAdjuster.asi` (and the .ini if you want to change something) in the game folder or in `scripts`,
with an ASI loader. Not inside the `modloader` folder: it has to start before Mod Loader patches the game.

Compatibility: with Mod Loader, IMG archives are left to Mod Loader. With an older skygfx (one that reads a few game
arrays at their fixed addresses), the III/VC visible entity list and the SA point lights keep the game's size; current
skygfx builds work with the moved arrays. With Proper Shaders the SA point lights keep the game's size as well.

With `Log = 1` in the ini's `[OPTIONS]`, `III.VC.SA.LimitAdjuster.log` next to the plugin lists what was changed. A limit that another mod already changed is
left to that mod.

### For other plugins

The plugin exports `OpenLA_GetVersion`, `OpenLA_GetLimit(name, &used, &capacity, &maximum)` and
`OpenLA_GetStreamingBudget()`.

### Compiling

Needs Visual Studio 2026. Clone with submodules (`git clone --recursive`), run `premake5.bat` and open
`build/OpenLA.slnx`.
