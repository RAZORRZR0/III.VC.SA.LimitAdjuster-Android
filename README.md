Open Limit Adjuster for Android
==============================

A port of [Open Limit Adjuster](https://github.com/ThirteenAG/III.VC.SA.LimitAdjuster) to **GTA San Andreas for
Android, version 2.11** (classic, `com.rockstargames.gtasa`, arm64-v8a). It is a native plugin for
[Mod Loader for Android](https://github.com/RAZORRZR0/modloader-android). The PC versions live in the original repository.

### Installing

Put `libIII.VC.SA.LimitAdjuster.so` in a folder under `modloader/` (for example `modloader/LimitAdjuster/`). At the
first start it writes `III.VC.SA.LimitAdjuster.ini` next to it, which can also be edited in game (Options → Mod Loader →
Mods). Changes apply at the next start. The log is in logcat, tag `OpenLA`.

### What it adjusts

The pools of `[SALIMITS]`, with the same keys and values as the PC version (`unlimited`, a number, `0`):

| Key | 2.11 | unlimited |
|---|---|---|
| PtrNodeSingle, PtrNodeDouble | 75000, 6000 | 1000000, 200000 |
| Peds, PedIntelligence (one count), Vehicles | 140, 140, 110 | 1000 |
| EntryInfoNode | 500 | 200000 |
| Buildings, Dummys | 14000, 3500 | 200000 (past 32,767 `CIplStore::RemoveIpl` is replaced, see below) |
| Objects | 350 | 20000 |
| ColModel | 10150 | 100000 |
| Task, Event | 500, 200 | 50000, 20000 |
| PointRoute, PatrolRoute, NodeRoute, TaskAllocator, PedAttractors | 64, 32, 64, 16, 64 | 4096 |
| VehicleStructs (vehicle models loaded at once) | 50 | 2000 |
| QuadTreeNodes | 400 | 100000 |
| EnvMapMaterials, EnvMapAtomics, SpecMapMaterials | 4096, 1024, 4096 | 200000, 100000, 200000 |
| RwObjectInstances (entities with their model loaded; when full, turning the camera deletes and remakes models) | 1500 | 20000 |
| VisibleEntityPtrs, VisibleLodPtrs, InvisibleEntityPtrs, VisibleSuperLodPtrs | 1000, 1000, 150, 50 | 20000 |
| AtomicModels, DamageAtomicModels, LodAtomicModels | 14000, 70, 1 | 20000 |
| TimeModels, LodTimeModels, WeaponModels, ClumpModels | 169, 1, 51, 92 | 20000 |
| VehicleModels, PedModels | 212, 278 | 20000 |
| EntityIpl (IPL files with instances; also the collision cache's per-file counts) | 40 (cache: 64) | 4096 |
| WorldSize (map size in units; off by default; sectors cost N x N x 16 bytes, 16 MB at 51200) | 6000 | 51200 |
| Paths (fastman92 FLA4 path nodes, e.g. Project Eagle's paths.img; off by default) | game's | FLA4 file |
| ModelIds (IDE model ids; off by default, as it moves the TXD and later streaming ids) | 20000 | 26432 |
| ColSlots (COL files; the stock map uses 252; off by default; each slot past 255 is one model id fewer) | 255 | 4095 |
| ImgArchives (IMG archives: gta.dat's IMG lines and Mod Loader's; each under 2 GB) | 8 | 127 |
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

`ImgArchives`: `CStreaming::ms_files` (8 images) moves through its GOT relocations; `AddImageToList` (unrolled for 8)
is replaced and the bound of the loop that reads each image's directory raised (in `LoadCdDirectory()` and inlined in
`Init2`). CdStream keeps the OS files in a table of 32, which
moves by repointing the `adrp`/`add` of its four users and raising `CdStreamOpen`'s bound; its name table moves through
the GOT. A file handle keeps the file number in its top byte, which `CdStreamClose` sign-extends: 127 at most. The game
seeks with a 32-bit offset, so each IMG must be under 2 GB.

`ModelIds`: streaming ids are one space (models, then TXD at 20000, COL, IPL, DAT, IFP, RRR, SCM, and four list heads
ending at 26316). `CModelInfo::ms_modelInfoPtrs` and `CStreaming::ms_aInfoForModel` move through their GOT relocations,
and the type bases move up by the extra model count: 182 `mov` constants in 95 functions (listed in
`src/modelids.inc`, each count checked before anything is written), the end-of-table offsets and list-head links in
`Init2`, the memset in `CModelInfo::Initialise` and seven folded `&ms_aInfoForModel[base]` offsets. The links are
int16, so 26432 is the ceiling: the increase goes in steps of 32, since loops the compiler unrolled (`LoadScene` walks every streaming id two at a time) count down to exactly 0. `CStreaming::Save`/`Load` keep 26316 entries, so saves stay compatible. A moved
array's exported symbol is pointed at the new one, so plugins that look it up later get it; plugins that looked it up
before the adjuster loaded keep reading the old one, which only covers ids under 20000.

`ColSlots`: `CColStore`'s pool holds 255 COL files, the stock map uses 252, and the game walks the slots in loops
bounded by `cmp #0xff`. After `CColStore::Initialise` the pool gets the new size (keeping slot 0), and the 12 loop
bounds and range checks are raised (`ConvertBufferToObject`'s `id - 25000 <= 254`). Each `CColModel` names its slot in
a byte at +0x28, followed by a flags byte and 6 bytes of padding; so does each 48-byte entry of the collision cache
(+0x2c). Those become halfwords in the padding (+0x2a, +0x2e): each `ldrb`/`strb` of them is turned into the same-size
`ldrh`/`strh` (14 sites in the COL loaders, `CColStore`, `CObject`, `CFileLoader::LoadObjectInstance` and `CColAccel`)
and two `and #0xff` of the slot number into `#0xffff`. COL streaming ids are 25000 + slot, so IPL and everything after
move up as with ModelIds, out of the same int16 room: ModelIds' ceiling drops by the slots added.

`WorldSize`: the world is 120 x 120 sectors of 50 units (`CWorld::ms_aSectors`, moved through the GOT). About 70
functions compute sectors inline (clamp to +-3000, divide by 50, add 60.0, clamp to 119, row x 120 as
`lsl #7; sub, lsl #3`, loops of 14400). The sectors stay 50 units and the grid becomes 256, 512 or 1024 a side, a power
of two so each of those stays one instruction of the same shape (listed in `src/worldsize.inc`; the 60.0 sites found
by following the value from the division to the add; each count checked before writing). The LOD grid keeps its 30
cells, made large enough to cover the world. The collision, IPL and entry-exit quadtrees share one +-3000 rectangle in
rodata, which grows (the collision and IPL trees one level deeper per doubling), as does the RenderWare world's box.
Paths, water, radar, zones, weather and time cycle boxes keep the original area.

`sortLODs` (the order `CRenderer` draws visible LODs in) is replaced by the same order with a null check: a PC LOD
model can be sorted before its vertex arrays exist, and the game's read address 0x30.

Project Eagle: `docs/project-eagle.md` says what it needs, and `tools/eagle/convert.py` converts regions of it into a
Mod Loader mod that adds them to the stock map.

The model accelerator (`CModelInfoAccelerator`) keeps a uint16 model id per DFF entry of every IMG directory in a
41100-byte array without a bound check, which map mods with more than 20550 models overflow; it gets 128 KB, enough
for its uint16 count.

Texture streaming: the mobile game loads textures as small mips first and swaps in the full ones at a fixed rate,
keeping a fixed number of full texels. HD texture mods run out of both, so walls, fences and the HUD stay blurry
or keep reloading (pop-in). `TextureStreamRate` scales the rate and `TextureStreamTexels` raises the cap.

Map streaming (Android only, idea from [Proper Streaming](https://www.mixmods.com.br) by Junior_Djjr and Jéssica
Natália, written anew from its documented behaviour):

| Key | Default | Effect |
|---|---|---|
| `PreloadLods` | 1 | Loads all LODs in the background once a game starts or loads, so the far map has no holes (stops at 3/4 of `MemoryAvailable`) |
| `PreloadLodMaxKB` | 100 | LODs this size or bigger are left to the game |
| `PreloadAnims` | 0 | Also loads all IFP animation files |
| `UnloadUnusedAfter` | 60 | Scenery no entity has used for this many seconds is unloaded (min 30, 0 = off) |
| `FreeMemoryAbove` | 95 | Above this % of `MemoryAvailable`, one least used model is unloaded every `FreeMemoryInterval` ms |
| `FreeMemoryInterval` | 120 | See above; twice as often above 98% |
| `MaxRAM` | 0 | Same unloading when the game uses more than this many MB of RAM (0 = off) |

Each IPL slot keeps its lowest and highest building and dummy index as 16-bit numbers, read only by
`CIplStore::RemoveIpl`. With either pool over 32,768 entries, RemoveIpl is replaced by one that scans the pools for the
slot's entities, as the game already does for objects.

Not ported yet: the other limits (alpha lists, coronas, shadows, lights, effects, water, script space). Their keys are ignored.

Every game address comes from an exported symbol of `libGame.so`. The pool element sizes are those of 2.11, so the
plugin checks the library's build id and leaves any other build alone.

### Building

Needs the Android NDK (r27), CMake with Ninja, and a built modloader-android checkout:

```sh
ML=/path/to/modloader-android ./build.sh    # build/libIII.VC.SA.LimitAdjuster.so
```

Android port by [RAZORRZR0](https://github.com/RAZORRZR0), based on the PC adjuster by ThirteenAG, LINK/2012 and
contributors (MIT, see `LICENSE`).
