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
2. **Streaming index space.** Move `ms_modelInfoPtrs` and `ms_aInfoForModel` to larger arrays (both are reached
   through the GOT) and move the type bases (TXD 20,000, COL 25,000, IPL 25,255, DAT 25,511, IFP 25,575, RRR 25,755,
   SCM 26,230, end 26,316): 46 + 20 + 47 + 16 + 12 + 6 + ... immediates, plus folded `&ms_aInfoForModel[base]` byte
   offsets. Up to 32,767 entries in all. TXD, COL and IPL store pools grow with it.
3. **World size.** Sectors (120 x 120), repeat sectors (16 x 16), LOD lists (30 x 30), the collision, IPL and
   streaming quadtree bounds, paths (8 x 8 areas of 750), water, radar and zone grids: float and integer constants
   for 3,000 / 50 / 120 / 60 / 750 in every user.
4. **Paths**: 4,096 node areas, with phase 3's world size.
5. **Buildings past 32,767**: IPL LOD indices are 16-bit; needs the same work as A for building indices.
6. **Converter (separate tool, Mac side)**: renumbering for B; PC TXDs to texture database PNGs per region, with
   name clashes between regions renamed in the models.
7. **Mod Loader**: register the mod's IMGs as game images instead of copying them into its one cached IMG (a 6 GB copy
   past the 2 GB offset limit). `ConvertBufferToObject` names a model's texture database after its image path: the
   text after the *first* backslash, minus `.IMG` (`TEXDB\GTA3.IMG` gives `GTA3`). Project Eagle's
   `S&S\CDIMAGES\LIBERTY\GAME_LC.IMG` gives `CDIMAGES\LIBERTY\GAME_LC`, which doesn't exist, and the game crashes in
   `TextureDatabaseRuntime::GetTexture` on the first model it loads from there. The images need paths one folder deep
   with a database of that name, or a hook that maps them to databases built by the converter.

Mod Loader's std.stream used to find its image by reading `ms_files` at the game's address; with the table moved it
now takes the slot `AddImageToList` returns. CLEO's PC address map points scripts that read `ms_files` at the old
table (8 entries).

Not portable either way: `PECore.asi` features (GPS route, pager, weather graph, radio and zone extensions, plates),
SilentPatch, skygfx and the SA-MP launcher. They are closed PC plugins.
