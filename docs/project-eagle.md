# Project Eagle on Android 2.11: what the adjuster needs

Project Eagle 2 (v1.3, June 2026) is a PC total conversion: about 30 new regions, 60 IMG archives (6.3 GB), 183 IDE
and 268 IPL files. On PC it runs on fastman92's limit adjuster (FLA). This note lists every limit it needs, what this
port and the other Android mods already cover, and the order of the work.

## What the mod uses (counted from its files)

| | Project Eagle | 2.11 as shipped | Covered today |
|---|---|---|---|
| IMG archives in `gta.dat` | 60 (VER2, biggest 759 MB) | 8 streaming slots (`CStreaming::ms_files`), 32 open files (CdStream) | **phase 1** |
| Model IDs (`dff`) | 59,503 distinct, highest 180,577 | 20,000 (`ms_modelInfoPtrs`) | no |
| TXD slots | 18,174 | 5,000 | no |
| COL files | 691 | 255 | no |
| Streamed IPL files | 244 binary + 268 text | 256 | text IPLs: EntityIpl (4096) |
| Path node files (`nodes*.dat`) | 4,097 (64 x 64 areas) | 64 (8 x 8) | no |
| SCM files in IMGs | 89 | 82 | no |
| IFP / RRR | 158 / 462 | 180 / 475 | fits |
| Placed objects (text IPLs alone) | 83,153 | Buildings 32,767 (this port's cap) | partly |
| Map extent | x -50,081..17,824, y -10,929..13,233 | +-3,000 (120 x 120 sectors of 50) | no |
| Textures | PC TXDs inside the IMGs | Android has no streamed TXDs: textures come from texture databases by name | Mod Loader converts loose TXDs, not ones in big IMGs |

FLA's settings in the mod (`fastman92limitAdjuster_GTASA.ini`) for reference: 200,000 DFF, 65,000 TXD and COL, 2,560
IPL, 512 IMG archives, world map 48,000, 100,000 buildings, 70,000 objects, 128,000 col models.

## The hard limit: 16-bit model numbers

The engine stores a model number as a signed 16-bit value: `CEntity` +0x32 (186 `ldrsh` loads of it in libGame.so,
428 `ldrh`), and `CStreamingInfo` links its lists with 16-bit indices into `ms_aInfoForModel` (dff, then txd, col, ipl,
dat, ifp, rrr, scm, one array). So every streamed file of every type shares one index space of 32,767.

Project Eagle's 59,503 models can't fit that even after renumbering, before counting its 18,174 TXDs. Two ways on:

- **A. Widen the indices** to unsigned 16 bits (65,535): every sign-extending load and every `< 0` test of a model
  number, plus the streaming links. Hundreds of sites, each read by hand; one missed site corrupts memory far from it.
- **B. Renumber and trim.** An offline tool renumbers IDE/IPL/binary IPL model IDs into a compact range and collapses
  TXD slots (on Android a TXD slot only names a texture database; the textures themselves are found by name), then
  ships a chosen set of regions that fits 32,767 streaming entries. San Andreas alone uses about 14,000.

B first: it can run a playable subset early and every limit below is needed by both.

## Phases

1. **IMG archives** (done, tested on the phone with 12 extra archives: a model read from archive 16 shows in game).
   `ms_files` moved to 127 slots through its GOT relocations; `AddImageToList` replaced (the game's is unrolled for
   8); the bound of the loop that reads each image's directory patched in `LoadCdDirectory()` and in its inlined copy
   in `Init2`; CdStream's file table moved to 255
   entries (the handle keeps the file in its top byte) by repointing its 4 users' `adrp/add`, and its 64-byte name
   table moved through the GOT. Each IMG must stay under 2 GB: `OS_FileSetPosition` takes a 32-bit offset.
2. **Model ids** (done, `ModelIds`, tested on the phone at 20,600 with a model at id 20,500 placed on Grove Street).
   `ms_modelInfoPtrs` and `ms_aInfoForModel` move through the GOT, and the type bases move up: 212 code sites (182
   `mov` constants, Init2's end offsets and list-head links, `CModelInfo::Initialise`'s memset, 7 folded offsets).
   Ceiling 26,432 model ids, since the CStreamingInfo links are int16 and the other types keep their counts (the
   increase goes in steps of 32: `LoadScene` walks the streaming ids two at a time down to exactly 0, and an odd total
   ran it past the table). Project
   Eagle has 59,503 distinct ids, so the converter (phase 6) still has to renumber and drop unused ones. Also fixed:
   the model accelerator's 20,550-entry array, which Project Eagle's 67,193 DFF entries would overflow.
   COL slots: `ColSlots`, up to 4095 (tested at 511). TXD and IPL slot counts (5,000 / 256) stay.
3. **World size** (done for the world itself, `WorldSize`, tested on the phone at 51,200 with a model and its
   collision at (15000, 8000): CJ stands on it, no crash; the stock map is unchanged). Project Eagle's placements
   span x -4,000..20,000 and y -12,000..13,300 (2 of 108,346 beyond +-24,000), so 51,200 (+-25,600) covers it.
   1024 x 1024 sectors of 50 (516 code sites in 67 functions), LOD cells of 1,712, bigger quadtrees and RenderWare
   box. Still at +-3000: water (the sea renders out there, but water levels and the water grid don't), radar and map
   menu, zones and popcycle, weather and time cycle boxes, and the paths (phase 4).
4. **Paths** (done, `Paths = <FLA4 paths.img>`; tested on the phone with Project Eagle's paths.img on the stock map, with WorldSize 51200: loads in 0.1 s, 471 code sites, traffic drives in its lanes in downtown Los Santos, peds walk, no crash; Project Eagle's own roads not yet tried, the map isn't installed).
   Project Eagle's `paths.img` is fastman92's `FLA4` format: 4,096 files `nodes0..4095.dat` (64 x 64 areas of 750),
   header `FF FF FF FF "FLA4"` + 5 counts; nodes of 44 bytes (the game's 28 + int32 x, y, z + 4); car path nodes of
   24 (the game's 14 + 2 + int32 x, y); links 4L + 768; car path links 4L (id, area); lengths and intersections
   L + 192 each; "EOF". 288,609 nodes, 597,134 links (all resolve), 151,470 car path nodes. How it fits the game:
   - x and y in whole units instead of eighths (365 decodes in 58 functions, 2 interior encodes); heights stay
     eighths. 1-unit precision for node positions.
   - the 64 areas stay 8 x 8, made 3,750 wide from -11,250 (each 5 x 5 FLA areas; chosen from the data), by
     changing CPathFind's region constants; all stay loaded (max 23,961 nodes, 50,110 links an area).
   - areas with more than 32,767 links: link arrays pointed at their middle, indices stored 32,768 lower (every
     read of a node's first link is signed).
   - car path addresses (6 + 10 bits): one table of 64 chunks of 1,024 behind the 64 areas' car path pointers;
     FLA areas within 3 of the player's get chunks (at most ~26,000 entries for Project Eagle) and the link entries
     naming them are rewritten as they come and go. The address's area part is only used to index that table and
     to check the area has nodes (28 places, all `cbz`), which all do.
   - road blocks off (roadblox.dat names vanilla nodes).
   Not covered: cars far from the player following routes into areas without car path entries (mission cars driven
   across the map with the player away); Project Eagle's own ROADBLOX.DAT; car generators and pickups, which also
   store positions in eighths (+-4,096), are their own item.
5. **Buildings past 32,767** (done, `Buildings`/`Dummys` up to 200,000; tested on the phone with both pools
   allocating from index 40,000, so all 12,700 stock buildings and dummies sat past 32,767: LS, SF and LV stream out
   and back in, 77 IPL removals, no crash). The only 16-bit building or dummy index
   is the IPL slot's range (`IplDef` +0x22..+0x28, min/max building and dummy pool index, int16), written by
   LoadIpl, LoadIplBoundingBox and IncludeEntity (inlined) and read only by `CIplStore::RemoveIpl`. With either pool
   over 32,768 entries RemoveIpl is replaced by a scan of the building, object and dummy pools for the slot's IPL
   byte (+0x4a), which the game already does for objects; slot 0 ("generic", never streamed) keeps the game's code.
   The wrapped values left in the range are harmless: nothing else reads them. Checked and fine as they are: LOD
   links (64-bit in the entity, index into the related IPL's entity array), CTheScripts building swaps (int32 pool
   index in saves), CColAccel's IPL cache, CPopulation's dummy scan, pool handles (index << 8). One per-file limit
   remains: LoadIpl reads a binary IPL's instance count with `ldrsh`, so one binary IPL holds at most 32,767.
6. **Converter** (done for Liberty City, `tools/eagle/convert.py`; tested on the phone: Staunton's streets, buildings,
   textures and collision in game, no crash). Mac side, Python 3 and `tools/eagle/txdpng` (C++, Mod Loader's TXD
   reader; build line in its header):
   ```
   python3 tools/eagle/convert.py --pe "<Project Eagle 2>" --ipl 'S&S\MAPS\LC\' --out "<mod folder>" \
       --stock-img gta3.img --stock-img gta_int.img [--reserve-ide <folder of another mod's IDEs>]
   ```
   `--stock-img` takes the Android game's IMGs (only their directories are read), `--reserve-ide` the IDEs of mods
   whose ids must not be reused. Copy the output folder into `modloader/` and set `ModelIds = 26432` and
   `WorldSize = 51200`. What it does:
   - takes the text IPLs under the `--ipl` prefixes and the binary `<name>_streamN.ipl` streamed with them. IPL file
     names must be unique across the regions converted together.
   - keeps placements of stock models (ids under 20,000 defined in Project Eagle's own copy of the SA IDEs, whose
     model is in the Android images) and gives every other placed model a new id from `--first-id` (20,000) up;
     models whose name the game already uses are renamed `pe<hex>`. Liberty: 97 stock models kept, 2,665 new ids.
   - copies the DFFs into one IMG per source IMG and merges their collision models into `--col-files` COL files
     (default 1): the game has 255 COL slots and uses 252, Project Props 4 takes 2 more. With the adjuster's
     `ColSlots` (tested at 511 with Liberty in 20 COL files, slots 254..273) each region can have many.
   - turns the TXDs the models use into one texture database per IMG (`texdb/<IMG>/<IMG>.txt`, `src/*.png`).
     Textures of the same name with different pixels get `<name>_<hash>` and the DFFs are rewritten to match; case
     variants become aliases. Textures over `--max-tex` (1024) are halved, sides that are not a power of two scaled
     down to one (the GL raster is a power of two and the copy overran it). Liberty: 6,237 textures, 2,479 renamed.
   - writes stub `.dxt/.etc/.pvr` `.tmb`, `.toc` and `.dat` files: `TextureDatabaseRuntime::Load` takes the GPU's
     format and its `SortEntries` needs a thumbnail and a data offset per entry. A `.tmb` record per non-alias
     entry in the `.txt`'s order: u32 (`HashString(name) & 0xFFFF` | 0x14010000 for 32-bit), u16 w, s16 h (negative
     = has mips), u32 data size + 4, u32 0, then the pixels (8 x 8 RGBA here). The `.toc` is the `.dat`'s size, then
     one u32 per entry.
   - writes the IDEs, the text IPLs (placements only), and `loader.txt` with the gta.dat lines.

   Not done: car generators, occluders and the other IPL sections are dropped (car generators and pickups store
   positions in eighths, +-4,096); placements whose model is missing would use a stock model (none in Liberty); top
   mip only; 45 texture names Liberty's models use exist nowhere in Project Eagle (`commer143` and others), so those
   surfaces are blank, as they would be on PC; no peds or traffic in Liberty until its paths are loaded (phase 4's
   `Paths` with Project Eagle's paths.img, not yet tried with the map). Other regions not converted yet.
7. **Mod Loader** (done, `android/std.stream.cpp`, tested with the Liberty mod). Before, Mod Loader copied a mod's
   IMG entries into its one cached IMG (6 GB for Project Eagle, past the 2 GB offset limit), and
   `ConvertBufferToObject` names a model's texture database after its image path, the text after the *first*
   backslash minus `.IMG`, so `S&S\CDIMAGES\LIBERTY\GAME_LC.IMG` asked for a database that doesn't exist and the
   game crashed in `TextureDatabaseRuntime::GetTexture`. Now:
   - a mod `.img` that a gta.dat `IMG` line names (from its `loader.txt`) is opened by the game in place, through
     the file-open transform; only the others are still merged into the cache.
   - `CTxdStore::SetCurrentTxd` is hooked: a name with no database tries the text after the last backslash, then a
     mod's `texdb/<name>/` (loaded on first use, files listed once), then falls back to `gta3`.
   - textures of a mod's database load from `texdb/<name>/src/<texture>.png` through the game's own PNG branch,
     as 32-bit RGBA.

   The adjuster also replaces `sortLODs` with the same order and a null check: a PC LOD model could be sorted before
   its vertex arrays existed.

Mod Loader's std.stream used to find its image by reading `ms_files` at the game's address; with the table moved it
now takes the slot `AddImageToList` returns. CLEO's PC address map points scripts that read `ms_files` at the old
table (8 entries).

Not portable either way: `PECore.asi` features (GPS route, pager, weather graph, radio and zone extensions, plates),
SilentPatch, skygfx and the SA-MP launcher. They are closed PC plugins.
