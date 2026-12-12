// Open Limit Adjuster for GTA San Andreas Android 2.11 (arm64), a native plugin loaded by Mod Loader for Android.
//
// The game's pools are created empty in CPools::Initialise. Right after it runs, each pool set in the ini gets new
// storage of the requested size, before anything is added, so nothing has to move. The arrays come from operator
// new[] like the game's own, so CPools::ShutDown frees them as usual. Only pages that are written cost memory.
//
// Every game address comes from an exported symbol. The element sizes below are those of this build of libGame.so,
// checked by its build id; any other build is left alone.
#include <android/log.h>
#include <link.h>
#include <malloc.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <array>
#include <utility>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <string>
#include <vector>
#include <new>
#include <shadowhook.h>
#include <xdl.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "OpenLA", __VA_ARGS__)

namespace
{
    const char* kGame = "libGame.so";
    // GTA San Andreas 2.11 (com.rockstargames.gtasa), arm64-v8a
    const uint8_t kBuildId[20] = { 0x84, 0xa3, 0xaf, 0x6e, 0x60, 0x20, 0x3e, 0xfe, 0x45, 0xdc,
                                   0x9f, 0x06, 0xb7, 0x7c, 0xe5, 0xca, 0x9e, 0x9d, 0xac, 0xc9 };

    struct CPool
    {
        uint8_t* objects;
        uint8_t* flags;
        int32_t size;
        int32_t firstFree;
        bool ownsAllocations;
    };

    struct PoolDef
    {
        const char* key;
        const char* symbol;     // CPool<T>* variable
        const char* creator;    // function that creates the pool
        uint32_t elemSize;
        uint32_t vanilla;       // the 2.11 count
        uint32_t ceiling;       // what unlimited gives
        int32_t setting = -1;   // from the ini: -1 unlimited, 0 the game's own, else a count
    };

    // Buildings and dummies past 32,767 need RemoveIpl below. 2.11 has no replays, so peds and vehicles need no
    // replay guard as on PC. Peds and PedIntelligence always have the same size.
    const char* kPools = "_ZN6CPools10InitialiseEv";
    const char* kQuadTree = "_ZN13CQuadTreeNode8InitPoolEv";
    const char* kVehicles = "_ZN17CVehicleModelInfo15SetupCommonDataEv";
    const char* kEnvMap = "_ZN24CCustomCarEnvMapPipeline10CreatePipeEv";
    PoolDef pools[] =
    {
        { "PtrNodeSingle",    "_ZN6CPools25ms_pPtrNodeSingleLinkPoolE", kPools, 16,  75000, 1000000 },
        { "Peds",             "_ZN6CPools11ms_pPedPoolE",               kPools, 2504, 140,  1000 },
        { "PedIntelligence",  "_ZN6CPools23ms_pPedIntelligencePoolE",   kPools, 1088, 140,  1000 },
        { "Vehicles",         "_ZN6CPools15ms_pVehiclePoolE",           kPools, 3176, 110,  1000 },
        { "PtrNodeDouble",    "_ZN6CPools25ms_pPtrNodeDoubleLinkPoolE", kPools, 24,  6000,  200000 },
        { "EntryInfoNode",    "_ZN6CPools21ms_pEntryInfoNodePoolE",     kPools, 40,  500,   200000 },
        { "Buildings",        "_ZN6CPools16ms_pBuildingPoolE",          kPools, 96,  14000, 200000 },
        { "Objects",          "_ZN6CPools14ms_pObjectPoolE",            kPools, 544, 350,   20000 },
        { "Dummys",           "_ZN6CPools13ms_pDummyPoolE",             kPools, 96,  3500,  200000 },
        { "ColModel",         "_ZN6CPools16ms_pColModelPoolE",          kPools, 56,  10150, 100000 },
        { "Task",             "_ZN6CPools12ms_pTaskPoolE",              kPools, 168, 500,   50000 },
        { "Event",            "_ZN6CPools13ms_pEventPoolE",             kPools, 88,  200,   20000 },
        { "PointRoute",       "_ZN6CPools18ms_pPointRoutePoolE",        kPools, 100, 64,    4096 },
        { "PatrolRoute",      "_ZN6CPools19ms_pPatrolRoutePoolE",       kPools, 420, 32,    4096 },
        { "NodeRoute",        "_ZN6CPools17ms_pNodeRoutePoolE",         kPools, 36,  64,    4096 },
        { "TaskAllocator",    "_ZN6CPools21ms_pTaskAllocatorPoolE",     kPools, 48,  16,    4096 },
        { "PedAttractors",    "_ZN6CPools20ms_pPedAttractorPoolE",      kPools, 236, 64,    4096 },
        { "QuadTreeNodes",    "_ZN13CQuadTreeNode20ms_pQuadTreeNodePoolE", kQuadTree, 64, 400, 100000 },
        { "VehicleStructs",   "_ZN17CVehicleModelInfo17CVehicleStructure11m_pInfoPoolE", kVehicles, 864, 50, 2000 },
        { "EnvMapMaterials",  "_ZN24CCustomCarEnvMapPipeline24m_gEnvMapPipeMatDataPoolE",  kEnvMap, 16, 4096, 200000 },
        { "EnvMapAtomics",    "_ZN24CCustomCarEnvMapPipeline24m_gEnvMapPipeAtmDataPoolE",  kEnvMap, 12, 1024, 100000 },
        { "SpecMapMaterials", "_ZN24CCustomCarEnvMapPipeline25m_gSpecMapPipeMatDataPoolE", kEnvMap, 16, 4096, 200000 },
    };

    // Streaming memory for models: CStreaming::Init2 sets 50 MB (15 MB on a low-spec device), PC 1.0's amount.
    // -1 auto, 0 the game's own, else bytes.
    int64_t memorySetting = -1;

    void* g_game;

    bool BuildIdMatches()
    {
        bool match = false;
        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) -> int {
            if (!info->dlpi_name || !strstr(info->dlpi_name, "libGame.so")) return 0;
            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                auto p = (const uint8_t*)(info->dlpi_addr + ph.p_vaddr), end = p + ph.p_memsz;
                while (p + 12 <= end)
                {
                    auto n = (const ElfW(Nhdr)*)p;
                    auto name = p + 12, desc = name + ((n->n_namesz + 3) & ~3u);
                    if (n->n_type == NT_GNU_BUILD_ID && n->n_descsz == sizeof(kBuildId))
                        *(bool*)out = memcmp(desc, kBuildId, sizeof(kBuildId)) == 0;
                    p = desc + ((n->n_descsz + 3) & ~3u);
                }
            }
            return 1;
        }, &match);
        return match;
    }

    void Resize(PoolDef& def)
    {
        if (def.setting == 0) return;
        auto var = (CPool**)xdl_sym(g_game, def.symbol, nullptr);
        if (!var || !*var) { LOG("%s: pool not found, left as it is", def.key); return; }
        CPool* pool = *var;
        uint32_t want = def.setting < 0 ? def.ceiling : std::min<uint32_t>(def.setting, def.ceiling);
        bool empty = pool->size == (int32_t)def.vanilla && pool->ownsAllocations;
        for (int32_t i = 0; empty && i < pool->size; i++) empty = pool->flags[i] & 0x80;
        if (!empty)
        {
            LOG("%s: %d slots instead of %u (changed by another mod?), left as it is", def.key, pool->size, def.vanilla);
            return;
        }
        if (want <= def.vanilla) return;     // pools only grow
        if (malloc_usable_size(pool->objects) < (size_t)def.vanilla * def.elemSize)
        {
            LOG("%s: storage smaller than expected, left as it is", def.key);
            return;
        }
        auto objects = new (std::nothrow) uint8_t[(size_t)want * def.elemSize];
        auto flags = new (std::nothrow) uint8_t[want];
        if (!objects || !flags)
        {
            delete[] objects; delete[] flags;
            LOG("%s: no memory for %u slots, left as it is", def.key, want);
            return;
        }
        memset(flags, 0x80, want);          // free, as the game's own constructor leaves them
        delete[] pool->objects;
        delete[] pool->flags;
        pool->objects = objects;
        pool->flags = flags;
        pool->size = want;
        LOG("%s: %u -> %u", def.key, def.vanilla, want);
    }

    void ResizeFrom(const char* creator)
    {
        for (auto& def : pools)
            if (def.creator == creator) Resize(def);
    }

    PoolDef* FindPool(const char* key)
    {
        for (auto& def : pools)
            if (!strcmp(def.key, key)) return &def;
        return nullptr;
    }

    uint32_t Wanted(const PoolDef& def)
    {
        return def.setting == 0 ? 0 : def.setting < 0 ? def.ceiling : std::min<uint32_t>(def.setting, def.ceiling);
    }

    void (*Pools_orig)();
    void Pools()
    {
        Pools_orig();
        // one count for both: the smaller, and 0 on either keeps both
        auto peds = FindPool("Peds"), intelligence = FindPool("PedIntelligence");
        int32_t both = (int32_t)std::min(Wanted(*peds), Wanted(*intelligence));
        peds->setting = intelligence->setting = both;
        ResizeFrom(kPools);
    }

    // A script asking for the handle of a missing entity (a null ped) makes CPools::Get*Ref index the flags with a
    // pointer far outside the pool. The game's own pools sit in its heap, where that read lands somewhere; a larger
    // pool can sit where it faults. Such pointers get handle -1, as upstream does on PC.
    bool InPool(const char* key, const void* object)
    {
        auto def = FindPool(key);
        auto var = def ? (CPool**)xdl_sym(g_game, def->symbol, nullptr) : nullptr;
        if (!var || !*var) return true;
        auto pool = *var;
        auto p = (const uint8_t*)object;
        return p >= pool->objects && p < pool->objects + (size_t)pool->size * def->elemSize;
    }

    int (*PedRef_orig)(void*);
    int PedRef(void* ped) { return InPool("Peds", ped) ? PedRef_orig(ped) : -1; }
    int (*VehicleRef_orig)(void*);
    int VehicleRef(void* vehicle) { return InPool("Vehicles", vehicle) ? VehicleRef_orig(vehicle) : -1; }
    int (*ObjectRef_orig)(void*);
    int ObjectRef(void* object) { return InPool("Objects", object) ? ObjectRef_orig(object) : -1; }
    void (*QuadTree_orig)();
    void QuadTree() { QuadTree_orig(); ResizeFrom(kQuadTree); }
    void (*Vehicles_orig)();
    void Vehicles() { Vehicles_orig(); ResizeFrom(kVehicles); }
    uint64_t (*EnvMap_orig)();
    uint64_t EnvMap() { uint64_t r = EnvMap_orig(); ResizeFrom(kEnvMap); return r; }

    // Entities with a model instance (RwObject) are kept in a fixed list: when it is full, CStreaming::AddEntity deletes
    // the oldest one's instance to make room. 2.11 makes it 1500 long (PC: 12000); with map mods and a long draw
    // distance more than that are in view, so every camera turn deletes instances and creates them again. -1 unlimited,
    // 0 the game's own, else a count.
    struct Link { void* data; Link* prev; Link* next; };
    struct LinkList { Link usedHead, usedTail, freeHead, freeTail; Link* links; };
    static_assert(sizeof(LinkList) == 0x68);
    constexpr int32_t kRwObjectsVanilla = 1500, kRwObjectsCeiling = 20000;
    int32_t rwObjectsSetting = -1;
    LinkList* rwObjects;
    void ResizeRwObjects()
    {
        const int32_t want = rwObjectsSetting < 0 ? kRwObjectsCeiling : rwObjectsSetting;
        LinkList& l = *rwObjects;
        // Only the empty list as Init2 leaves it: entities hold pointers to their link once added
        if (want <= kRwObjectsVanilla || !l.links || l.usedHead.next != &l.usedTail) return;
        Link* links = new (std::nothrow) Link[want];
        if (!links) return;
        // shortcut: the game's 36 KB array is not freed, so it is never freed with an allocator other than its own
        l.links = links;
        l.freeHead.next = &links[0]; links[0].prev = &l.freeHead;
        for (int32_t i = 0; i < want - 1; i++) { links[i].next = &links[i + 1]; links[i + 1].prev = &links[i]; }
        links[want - 1].next = &l.freeTail; l.freeTail.prev = &links[want - 1];
        LOG("RwObjectInstances: %d -> %d", kRwObjectsVanilla, want);
    }

    int32_t* memoryAvailable;
    void (*Init2_orig)();
    void Init2()
    {
        Init2_orig();
        if (rwObjects && rwObjectsSetting) ResizeRwObjects();
        if (!memorySetting || !memoryAvailable) return;
        int64_t ram = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE);
        // auto: a sixteenth of the RAM, at most 512 MB (256 MB on a 4 GB phone)
        int64_t want = memorySetting > 0 ? memorySetting : std::min<int64_t>(ram / 16, 512 << 20);
        want = std::min<int64_t>(want, INT32_MAX);
        if (want > *memoryAvailable)
        {
            LOG("MemoryAvailable: %d -> %lld MB", *memoryAvailable >> 20, (long long)(want >> 20));
            *memoryAvailable = (int32_t)want;
        }
    }

    // Each IPL slot (IplDef, 52 bytes) keeps the lowest and highest building and dummy index it holds as int16 (+0x22
    // .. +0x28), written by LoadIpl, LoadIplBoundingBox and IncludeEntity (inlined) and read only by RemoveIpl, which
    // deletes the slot's entities in that range. Past 32,767 they wrap, so RemoveIpl is replaced by one that scans the
    // whole pools for the slot's entities (+0x4a, the IPL byte), as the game already does for objects. Slot 0 is
    // "generic", never streamed; it keeps the game's code.
    void (*RemoveIpl_orig)(int);
    void (*WorldAdd)(void*);
    void (*WorldRemove)(void*);
    void (*RemoveCarGenerators)(uint8_t);
    CPool **iplPool, **buildingPool, **dummyPool, **objectPool;

    void RemoveFrom(CPool* pool, uint32_t elemSize, int ipl, bool object)
    {
        for (int32_t i = 0; i < pool->size; i++)
        {
            if (pool->flags[i] & 0x80) continue;
            uint8_t* e = pool->objects + (size_t)i * elemSize;
            if (e[0x4a] != ipl) continue;
            if (object && *(void**)(e + 0x1e8)) WorldAdd(*(void**)(e + 0x1e8));    // the object's dummy goes back
            WorldRemove(e);
            (*(void (***)(void*))e)[1](e);                                         // deleting destructor
        }
    }

    void RemoveIpl(int ipl)
    {
        CPool* defs = *iplPool;
        if (ipl <= 0 || ipl >= defs->size || (defs->flags[ipl] & 0x80)
            || ((*buildingPool)->size <= 32768 && (*dummyPool)->size <= 32768))
            return RemoveIpl_orig(ipl);
        defs->objects[(size_t)ipl * 0x34 + 0x2d] = 0;   // not loaded
        RemoveFrom(*buildingPool, 96, ipl, false);
        RemoveFrom(*objectPool, 544, ipl, true);
        RemoveFrom(*dummyPool, 96, ipl, false);
        RemoveCarGenerators((uint8_t)ipl);
    }

    // ---- LOD sorting ----
    // CRenderer sorts the visible LODs with sortLODs, by the id of their first atomic's vertex arrays (geometry +0x98,
    // its instance data, +0x5c). A PC model (Project Eagle's LODs) can be drawn before its arrays exist: the handle is
    // 0 and emu_ArraysGetID reads address 0x30. Same order as the game, with that handle checked as the others are.
    void* (*GetFirstAtomic)(void*);
    uint64_t LodArraysId(const void* e)
    {
        uint8_t* rw = *(uint8_t**)((uint8_t*)e + 0x20);
        if (!rw) return 0;
        uint8_t* atomic = rw[0] == 1 ? rw : (uint8_t*)GetFirstAtomic(rw);   // RwObject type 1: an atomic, else a clump
        uint8_t* geometry = atomic ? *(uint8_t**)(atomic + 0x30) : nullptr;
        uint8_t* inst = geometry ? *(uint8_t**)(geometry + 0x98) : nullptr;
        uint8_t* arrays = nullptr;
        if (inst) memcpy(&arrays, inst + 0x5c, 8);
        return arrays ? *(uint64_t*)(arrays + 0x30) : 0;
    }
    int (*sortLODs_orig)(const void*, const void*);
    int SortLods(const void* a, const void* b)
    {
        uint64_t ka = LodArraysId(*(void* const*)a), kb = LodArraysId(*(void* const*)b);
        return kb > ka ? 1 : kb < ka ? -1 : 0;
    }

    // ---- arrays moved through libGame's relocations ----
    // Code reaches the game's exported arrays only through their GOT slot (R_AARCH64_GLOB_DAT), so pointing every
    // relocated pointer to the old array at a larger copy moves the array. The render lists below have no bound check
    // in the game: past the end they overwrite what follows.
    struct ArrayDef
    {
        const char* key;
        const char* symbol;
        uint32_t elemSize;
        uint32_t vanilla;
        uint32_t ceiling;
        int32_t setting = -1;
    };

    ArrayDef arrays[] =
    {
        { "VisibleEntityPtrs",   "_ZN9CRenderer21ms_aVisibleEntityPtrsE",   8, 1000, 20000 },
        { "VisibleLodPtrs",      "_ZN9CRenderer18ms_aVisibleLodPtrsE",      8, 1000, 20000 },
        { "InvisibleEntityPtrs", "_ZN9CRenderer23ms_aInVisibleEntityPtrsE", 8, 150,  20000 },
        { "VisibleSuperLodPtrs", "_ZN9CRenderer23ms_aVisibleSuperLodPtrsE", 8, 50,   20000 },
    };

    uintptr_t g_base;
    const ElfW(Rela)* g_rela;
    size_t g_relaCount;
    ElfW(Sym)* g_dynsym;

    bool ReadRelocations()
    {
        dl_iterate_phdr([](dl_phdr_info* info, size_t, void*) -> int {
            if (!info->dlpi_name || !strstr(info->dlpi_name, "libGame.so")) return 0;
            g_base = info->dlpi_addr;
            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                if (info->dlpi_phdr[i].p_type != PT_DYNAMIC) continue;
                size_t size = 0;
                for (auto d = (const ElfW(Dyn)*)(g_base + info->dlpi_phdr[i].p_vaddr); d->d_tag != DT_NULL; d++)
                {
                    if (d->d_tag == DT_RELA) g_rela = (const ElfW(Rela)*)(g_base + d->d_un.d_ptr);
                    if (d->d_tag == DT_RELASZ) size = d->d_un.d_val;
                    if (d->d_tag == DT_SYMTAB) g_dynsym = (ElfW(Sym)*)(g_base + d->d_un.d_ptr);
                }
                g_relaCount = size / sizeof(ElfW(Rela));
            }
            return 1;
        }, nullptr);
        return g_rela && g_relaCount;
    }

    bool WritePointer(void** slot, void* value)
    {
        long page = sysconf(_SC_PAGESIZE);
        auto start = (void*)((uintptr_t)slot & ~(uintptr_t)(page - 1));
        if (mprotect(start, page, PROT_READ | PROT_WRITE)) return false;
        *slot = value;
        mprotect(start, page, PROT_READ);     // the GOT is read-only after loading (RELRO)
        return true;
    }

    // returns the new array, or null when the array stays where it is. The array's exported symbol is pointed at the
    // new one too, so plugins that look it up later (dlsym, xdl_sym) get the new array and its size; those that looked
    // it up earlier keep the old one.
    uint8_t* Move(ArrayDef& def)
    {
        if (def.setting == 0) return nullptr;
        size_t symSize = 0;
        auto old = (uint8_t*)xdl_sym(g_game, def.symbol, &symSize);
        uint32_t want = def.setting < 0 ? def.ceiling : std::min<uint32_t>(def.setting, def.ceiling);
        if (!old || symSize != (size_t)def.vanilla * def.elemSize)
        {
            LOG("%s: not the expected array, left as it is", def.key);
            return nullptr;
        }
        if (want <= def.vanilla) return nullptr;
        auto copy = (uint8_t*)calloc(want, def.elemSize);
        if (!copy) return nullptr;
        memcpy(copy, old, symSize);
        int moved = 0;
        ElfW(Sym)* symbol = nullptr;
        for (size_t i = 0; i < g_relaCount; i++)
        {
            auto slot = (void**)(g_base + g_rela[i].r_offset);
            if (*slot != old || !WritePointer(slot, copy)) continue;
            moved++;
            if (uint32_t n = ELF64_R_SYM(g_rela[i].r_info); n && g_dynsym && g_base + g_dynsym[n].st_value == (uintptr_t)old)
                symbol = &g_dynsym[n];
        }
        if (!moved) { free(copy); LOG("%s: no reference found, left as it is", def.key); return nullptr; }
        if (symbol)
        {
            long page = sysconf(_SC_PAGESIZE);
            auto start = (uintptr_t)symbol & ~(uintptr_t)(page - 1);
            size_t len = (uintptr_t)(symbol + 1) - start;        // the symbol may straddle two pages of the read-only segment
            if (!mprotect((void*)start, len, PROT_READ | PROT_WRITE))
            {
                symbol->st_value = (uintptr_t)copy - g_base;    // wraps when the copy is below the library; so does the lookup
                symbol->st_size = (size_t)want * def.elemSize;
                mprotect((void*)start, len, PROT_READ | PROT_EXEC);     // it is in the library's first, R+X segment
            }
        }
        LOG("%s: %u -> %u (%d references)", def.key, def.vanilla, want, moved);
        return copy;
    }

    template<class F> void Hook(const char* name, F* repl, F** orig);

    // ---- model info stores (IDE definitions) ----
    // A store is { int count; T entries[N]; }, static in the game and filled by CModelInfo::Add*Model without a bound
    // check. Each Add is: entry = &entries[count++]; entry->Init() (virtual slot 7); ms_modelInfoPtrs[id] = entry.
    // Only CModelInfo::Initialise, ShutDown and the Add functions use a store, so the store stays where it is and,
    // once full, Add hands out entries from extra storage, each a copy of an untouched entry of the store (the game
    // constructs the static entries once, at load). ShutDown also shuts the extra entries down (virtual slot 8).
    // The store's address and entry size are read from its Add function.
    struct StoreDef
    {
        const char* key;
        const char* add;        // CModelInfo::Add*Model(int)
        uint32_t elemSize;
        uint32_t vanilla;
        uint32_t ceiling;
        int32_t setting = -1;
        uint8_t* store = nullptr;   // { int count; pad; entries }
        uint8_t* extra = nullptr;
        uint32_t extraSize = 0, extraCount = 0;
        uint8_t* pristine = nullptr;
        void* (*orig)(int) = nullptr;
    };

    StoreDef stores[] =
    {
        { "AtomicModels",       "_ZN10CModelInfo14AddAtomicModelEi",       72,   14000, 20000 },
        { "DamageAtomicModels", "_ZN10CModelInfo20AddDamageAtomicModelEi", 80,   70,    20000 },
        { "LodAtomicModels",    "_ZN10CModelInfo17AddLodAtomicModelEi",    80,   1,     20000 },
        { "TimeModels",         "_ZN10CModelInfo12AddTimeModelEi",         80,   169,   20000 },
        { "LodTimeModels",      "_ZN10CModelInfo15AddLodTimeModelEi",      80,   1,     20000 },
        { "WeaponModels",       "_ZN10CModelInfo14AddWeaponModelEi",       88,   51,    20000 },
        { "ClumpModels",        "_ZN10CModelInfo13AddClumpModelEi",        80,   92,    20000 },
        { "VehicleModels",      "_ZN10CModelInfo15AddVehicleModelEi",      1712, 212,   20000 },
        { "PedModels",          "_ZN10CModelInfo11AddPedModelEi",          120,  278,   20000 },
    };
    constexpr int kModelIdsVanilla = 20000, kStreamIdsVanilla = 26316;          // see ModelIds below
    // 26432: CStreamingInfo links are int16, and ModelIds grows in steps of 32 (SetupModelIds); ColSlots takes from
    // the same room
    constexpr int kModelIdsCeiling = kModelIdsVanilla + ((32767 - kStreamIdsVanilla) & ~31);
    constexpr int kColSlotsVanilla = 255, kColSlotsCeiling = 4095;     // cmp immediates of the slot loops: 12 bits
    int modelIds = kModelIdsVanilla;     // CModelInfo::ms_modelInfoPtrs, as the game uses it
    int colSlots = kColSlotsVanilla;     // CColStore::ms_pColPool's size
    int colDelta = 0;                    // extra streaming ids before IPL: IPL, DAT, IFP, RRR and SCM move up by this too
    void** modelInfoPtrs;

    // adrp xN, page / add xN, xN, #lo / mov w10, #size among the first instructions of an Add function
    bool DecodeStore(StoreDef& def)
    {
        size_t size = 0;
        auto code = (const uint32_t*)xdl_sym(g_game, def.add, &size);
        if (!code) return false;
        uintptr_t page = 0, address = 0;
        uint32_t elem = 0;
        for (int i = 0; i < 10 && i * 4 < (int)size; i++)
        {
            uint32_t insn = code[i];
            if ((insn & 0x9f00001f) == 0x90000008)                              // adrp x8
            {
                int64_t imm = ((insn >> 29) & 3) | (((int64_t)(insn >> 5) & 0x7ffff) << 2);
                if (imm & (1 << 20)) imm -= 1 << 21;
                page = ((uintptr_t)&code[i] & ~(uintptr_t)0xfff) + (imm << 12);
            }
            else if ((insn & 0xffc003ff) == 0x91000108 && page)                 // add x8, x8, #imm
                address = page + ((insn >> 10) & 0xfff);
            else if ((insn & 0xffe0001f) == 0x5280000a)                         // mov w10, #imm
                elem = (insn >> 5) & 0xffff;
        }
        if (!address || elem != def.elemSize) return false;
        def.store = (uint8_t*)address;
        return true;
    }

    void* AddExtra(StoreDef& def, int id)
    {
        if (*(int32_t*)def.store < (int32_t)def.vanilla || !def.extra)
            return def.orig(id);
        if (id < 0 || id >= modelIds || def.extraCount >= def.extraSize)
        {
            LOG("%s: no room for model %d (%u more than the game's %u), stopping", def.key, id, def.extraCount, def.vanilla);
            abort();     // the game would write past the store and fail later, somewhere unrelated
        }
        if (!def.extraCount) LOG("%s: the game's %u are full, model %d and later use the extra room", def.key, def.vanilla, id);
        auto entry = def.extra + (size_t)def.extraCount++ * def.elemSize;
        memcpy(entry, def.pristine, def.elemSize);
        auto vtable = *(void (***)(void*))entry;
        vtable[7](entry);
        modelInfoPtrs[id] = entry;
        return entry;
    }

    template<size_t I> void* AddHook(int id) { return AddExtra(stores[I], id); }
    template<size_t... I> constexpr auto MakeAddHooks(std::index_sequence<I...>)
    {
        return std::array<void* (*)(int), sizeof...(I)>{ &AddHook<I>... };
    }
    const auto addHooks = MakeAddHooks(std::make_index_sequence<std::size(stores)>());

    void (*ModelShutDown_orig)();
    void ModelShutDown()
    {
        ModelShutDown_orig();
        for (auto& def : stores)
        {
            for (uint32_t i = 0; i < def.extraCount; i++)
            {
                auto entry = def.extra + (size_t)i * def.elemSize;
                (*(void (***)(void*))entry)[8](entry);
            }
            def.extraCount = 0;
        }
    }

    void (*ModelInitialise_orig)();
    void ModelInitialise()
    {
        for (auto& def : stores) def.extraCount = 0;
        ModelInitialise_orig();
    }

    void SetupStores()
    {
        modelInfoPtrs = (void**)xdl_sym(g_game, "_ZN10CModelInfo16ms_modelInfoPtrsE", nullptr);
        if (!modelInfoPtrs) { LOG("model stores: ms_modelInfoPtrs not found, left as they are"); return; }
        bool any = false;
        for (size_t i = 0; i < std::size(stores); i++)
        {
            auto& def = stores[i];
            uint32_t want = def.setting == 0 ? 0 : def.setting < 0 ? def.ceiling : std::min<uint32_t>(def.setting, def.ceiling);
            if (want <= def.vanilla) continue;
            if (!DecodeStore(def)) { LOG("%s: add function changed, left as it is", def.key); continue; }
            // the last entry is untouched until the store is full, and the game hasn't added any model yet
            def.pristine = (uint8_t*)malloc(def.elemSize);
            def.extraSize = want - def.vanilla;
            def.extra = (uint8_t*)calloc(def.extraSize, def.elemSize);
            if (!def.pristine || !def.extra) { LOG("%s: no memory, left as it is", def.key); continue; }
            memcpy(def.pristine, def.store + 8 + (size_t)(def.vanilla - 1) * def.elemSize, def.elemSize);
            if (!shadowhook_hook_sym_name(kGame, def.add, (void*)addHooks[i], (void**)&def.orig))
            {
                LOG("%s hook failed: %s", def.add, shadowhook_to_errmsg(shadowhook_get_errno()));
                free(def.extra); def.extra = nullptr;
                continue;
            }
            any = true;
            LOG("%s: %u -> %u (%d in use)", def.key, def.vanilla, want, *(int32_t*)def.store);
        }
        if (any)
        {
            Hook("_ZN10CModelInfo8ShutDownEv", ModelShutDown, &ModelShutDown_orig);
            Hook("_ZN10CModelInfo10InitialiseEv", ModelInitialise, &ModelInitialise_orig);
        }
    }

    // ---- IPL files with instances (EntityIpl) ----
    // Each IPL file read by CFileLoader::LoadScene (the gta.dat ones, and those mods add) gets an index array of its
    // entities, kept in a static table of 40 pointers; CIplStore::GetNewIplEntityIndexArray has no bound check, and
    // past 40 it overwrites gCdImageNames (the next model load crashes on a garbage image name). The collision cache
    // (CColAccel) also counts the entities of each such file, in m_iSectionSize, a heap array of 64 ints that
    // startCache allocates and that neither the cache build nor the cinfo.bin load bounds. The five functions that use
    // the table load its address with an adrp/add pair, pointed here at a bigger table; startCache's allocation size
    // is a "mov w0, #0x100" before its first operator new[], raised to match.
    const uint32_t kIplTableVanilla = 40, kIplSectionsVanilla = 64, kIplCeiling = 4096;
    int32_t iplSetting = -1;
    uint32_t iplCapacity;
    void* iplTable[kIplCeiling];
    int32_t* iplCount;
    int (*NewIplArray_orig)(int);

    int NewIplArray(int entities)
    {
        if ((uint32_t)*iplCount >= iplCapacity)
        {
            LOG("EntityIpl: more than %u IPL files with instances; raise EntityIpl", iplCapacity);
            abort();
        }
        return NewIplArray_orig(entities);
    }

    // the address an "adrp xN; add xN, xN, #imm" pair at p builds, or 0 if p isn't such a pair
    uintptr_t AdrpAdd(const uint32_t* p)
    {
        uint32_t a = p[0], b = p[1], rd = a & 31;
        if ((a & 0x9f000000) != 0x90000000 || (b & 0xffc00000) != 0x91000000 || (b & 31) != rd || ((b >> 5) & 31) != rd)
            return 0;
        int64_t pages = (int64_t)((((a >> 5) & 0x7ffff) << 2) | ((a >> 29) & 3)) << 43 >> 43;   // signed 21 bits
        return ((uintptr_t)p & ~(uintptr_t)0xfff) + (pages << 12) + ((b >> 10) & 0xfff);
    }

    bool WriteCode(uint32_t* p, const uint32_t* code, size_t n)
    {
        long page = sysconf(_SC_PAGESIZE);
        auto start = (uintptr_t)p & ~(uintptr_t)(page - 1);
        if (mprotect((void*)start, page * 2, PROT_READ | PROT_WRITE | PROT_EXEC)) return false;
        memcpy(p, code, n * 4);
        __builtin___clear_cache((char*)p, (char*)(p + n));
        mprotect((void*)start, page * 2, PROT_READ | PROT_EXEC);
        return true;
    }

    // whether the "adrp xN; add xN, xN, #lo" pair at p can be made to build `to` (adrp reaches +-4 GB)
    bool AdrpReaches(const uint32_t* p, uintptr_t to)
    {
        int64_t pages = (int64_t)(to >> 12) - (int64_t)((uintptr_t)p >> 12);
        return pages >= -(1 << 20) && pages < (1 << 20);
    }

    bool RepointAdrpAdd(uint32_t* p, uintptr_t to)
    {
        int64_t pages = (int64_t)(to >> 12) - (int64_t)((uintptr_t)p >> 12);
        uint32_t code[2] = {
            0x90000000u | ((uint32_t)(pages & 3) << 29) | ((uint32_t)((pages >> 2) & 0x7ffff) << 5) | (p[0] & 31),
            (p[1] & 0xffc003ff) | (uint32_t)((to & 0xfff) << 10) };
        return AdrpReaches(p, to) && WriteCode(p, code, 2);
    }

    // the one instruction of a function that is `cmp xN, #imm` (any N); null if none or several
    uint32_t* FindCmp(const char* function, uint32_t imm)
    {
        size_t size = 0;
        auto f = (uint32_t*)xdl_sym(g_game, function, &size);
        uint32_t* found = nullptr;
        for (size_t i = 0; f && i < size / 4; i++)
            if ((f[i] & 0xfffffc1f) == (0xf100001fu | imm << 10)) { if (found) return nullptr; found = f + i; }
        return found;
    }

    bool SetCmp(uint32_t* p, uint32_t imm)
    {
        uint32_t insn = (*p & 0xffc003ff) | (imm & 0xfff) << 10;
        return WriteCode(p, &insn, 1);
    }

    void SetupIpl()
    {
        if (iplSetting == 0) return;
        iplCapacity = std::max(kIplSectionsVanilla, iplSetting < 0 ? kIplCeiling : std::min<uint32_t>(iplSetting, kIplCeiling));
        const char* users[] = { "_ZN9CIplStore25GetNewIplEntityIndexArrayEi", "_ZN9CIplStore22GetIplEntityIndexArrayEi",
                                "_ZN9CIplStore7LoadIplEiPhi", "_ZN9CIplStore18LoadIplBoundingBoxEiPhi",
                                "_ZN9CIplStore8ShutdownEv" };
        // the table is where GetNewIplEntityIndexArray stores the new array: its only adrp/add pair
        size_t size = 0;
        auto f = (const uint32_t*)xdl_sym(g_game, users[0], &size);
        uintptr_t table = 0;
        for (size_t i = 0; f && i + 1 < size / 4; i++)
            if (uintptr_t t = AdrpAdd(f + i)) { if (table) { table = 0; break; } table = t; }
        if (!table) { LOG("EntityIpl: table not found, left as it is"); return; }

        std::vector<uint32_t*> sites;
        for (auto name : users)
        {
            auto p = (uint32_t*)xdl_sym(g_game, name, &size);
            int found = 0;
            for (size_t i = 0; p && i + 1 < size / 4; i++)
                if (AdrpAdd(p + i) == table) { sites.push_back(p + i); found++; }
            if (found != 1) { LOG("EntityIpl: %s uses the table %d times, left as it is", name, found); return; }
        }
        auto ours = (uintptr_t)iplTable;
        for (auto p : sites)
            if (!AdrpReaches(p, ours)) { LOG("EntityIpl: new table out of adrp range, left as it is"); return; }
        // the count is the int GetNewIplEntityIndexArray loads: "ldrsw x8, [xN, #imm]" from an adrp page
        iplCount = nullptr;
        for (size_t i = 0; i + 1 < size / 4 && f; i++)
        {
            uint32_t a = f[i];
            if ((a & 0x9f000000) != 0x90000000) continue;
            for (size_t j = i + 1; j < size / 4 && j < i + 4; j++)
                if ((f[j] & 0xffc00000) == 0xb9800000 && ((f[j] >> 5) & 31) == (a & 31))   // ldrsw xT, [xN, #imm*4]
                {
                    int64_t pages = (int64_t)((((a >> 5) & 0x7ffff) << 2) | ((a >> 29) & 3)) << 43 >> 43;
                    iplCount = (int32_t*)(((uintptr_t)(f + i) & ~(uintptr_t)0xfff) + (pages << 12) + ((f[j] >> 10) & 0xfff) * 4);
                }
        }
        if (!iplCount) { LOG("EntityIpl: count not found, left as it is"); return; }

        // startCache: the first "mov w0, #0x100" (operator new[] of m_iSectionSize)
        auto sc = (uint32_t*)xdl_sym(g_game, "_ZN9CColAccel10startCacheEv", &size);
        uint32_t* movSize = nullptr;
        for (size_t i = 0; sc && i < size / 4; i++)
            if (sc[i] == 0x52802000) { movSize = sc + i; break; }      // mov w0, #0x100
        if (!movSize) { LOG("EntityIpl: collision cache allocation not found, left as it is"); return; }

        memcpy(iplTable, (void*)table, kIplTableVanilla * sizeof(void*));
        for (auto p : sites)
            if (!RepointAdrpAdd(p, ours)) { LOG("EntityIpl: cannot write code"); abort(); }   // half-moved table
        uint32_t mov = 0x52800000 | ((iplCapacity * 4) << 5);         // mov w0, #capacity*4
        if (!WriteCode(movSize, &mov, 1)) LOG("EntityIpl: collision cache left at %u sections", kIplSectionsVanilla);
        Hook("_ZN9CIplStore25GetNewIplEntityIndexArrayEi", NewIplArray, &NewIplArray_orig);
        LOG("EntityIpl: %u -> %u", kIplTableVanilla, iplCapacity);
    }

    // ---- IMG archives (ImgArchives) ----
    // CStreaming::ms_files holds 8 images { char name[40]; bool notPlayerImg; int cdHandle; } (48 bytes); a model's
    // CStreamingInfo keeps its image as a byte. AddImageToList (unrolled for 8) and the loop that reads every image's
    // directory (up to 7, in LoadCdDirectory() and inlined in Init2) bound it; everything else indexes it through its GOT slot. Each image is opened with CdStreamOpen, which keeps 32
    // OS files in a static table (its users load it with adrp/add) and their names in gCdImageNames (64 bytes each,
    // through the GOT), and returns the file number in a handle's top byte. CdStreamClose sign-extends that byte, so
    // there are at most 127 files.
    constexpr uint32_t kImgVanilla = 8, kCdFilesVanilla = 32, kImgCeiling = 127, kImgFileSize = 48;
    int32_t imgSetting = -1;
    ArrayDef imgFilesDef { "ImgArchives", "_ZN10CStreaming8ms_filesE", kImgFileSize, kImgVanilla, kImgCeiling };
    // CdStreamOpen's search stops at the bound and uses that slot too when all are taken: one more entry
    ArrayDef cdNamesDef  { "ImgArchives (names)", "gCdImageNames", 64, kCdFilesVanilla, kImgCeiling + 1 };
    uint8_t* imgFiles;
    uint32_t imgCount;
    void* cdFiles[kImgCeiling + 1];
    int (*CdStreamOpen)(const char*, bool);

    int AddImageToList(const char* name, bool notPlayerImg)
    {
        for (uint32_t i = 0; i < imgCount; i++)
        {
            uint8_t* file = imgFiles + (size_t)i * kImgFileSize;
            if (file[0]) continue;
            strncpy((char*)file, name, 39);
            file[39] = 0;
            int32_t handle = CdStreamOpen(name, false);
            file[0x28] = notPlayerImg;
            memcpy(file + 0x2c, &handle, 4);
            if (!handle && i) LOG("ImgArchives: %s could not be opened", name);    // handle 0 is file 0, gta3
            if (i >= kImgVanilla) LOG("ImgArchives: %u %s", i, name);
            return (int)i;
        }
        LOG("ImgArchives: all %u in use, %s not loaded; raise ImgArchives", imgCount, name);
        return 0;       // the game's own answer when full
    }
    int (*AddImageToList_orig)(const char*, bool);

    // clears the 8 entries; the extra ones are cleared here (a restart reads gta.dat again)
    void (*InitImageList_orig)();
    void InitImageList()
    {
        memset(imgFiles + kImgVanilla * kImgFileSize, 0, (imgCount - kImgVanilla) * kImgFileSize);
        InitImageList_orig();
    }

    void SetupImgs()
    {
        if (imgSetting == 0) return;
        uint32_t want = imgSetting < 0 ? kImgCeiling : std::min<uint32_t>(imgSetting, kImgCeiling);
        if (want <= kImgVanilla) return;
        const char* users[] = { "_Z12CdStreamOpenPKcb", "_Z12CdStreamReadiPvjj", "_Z13CdStreamClosei", "_Z12CdStreamIniti" };
        CdStreamOpen = (int (*)(const char*, bool))xdl_sym(g_game, users[0], nullptr);
        uint32_t* openBound = FindCmp(users[0], kCdFilesVanilla);
        uint32_t* dirBound = FindCmp("_ZN10CStreaming15LoadCdDirectoryEv", kImgVanilla - 1);
        uint32_t* initBound = FindCmp("_ZN10CStreaming5Init2Ev", kImgVanilla - 1);
        if (!CdStreamOpen || !openBound || !dirBound || !initBound) { LOG("ImgArchives: code changed, left as it is"); return; }

        // the file table is CdStreamOpen's first adrp/add pair; each user builds it once
        size_t size = 0;
        auto open = (const uint32_t*)CdStreamOpen;
        xdl_sym(g_game, users[0], &size);
        uintptr_t table = 0;
        for (size_t i = 0; !table && i + 1 < size / 4; i++) table = AdrpAdd(open + i);
        std::vector<uint32_t*> sites;
        for (auto name : users)
        {
            auto p = (uint32_t*)xdl_sym(g_game, name, &size);
            int found = 0;
            for (size_t i = 0; p && i + 1 < size / 4; i++)
                if (AdrpAdd(p + i) == table && AdrpReaches(p + i, (uintptr_t)cdFiles)) { sites.push_back(p + i); found++; }
            if (!table || found != 1) { LOG("ImgArchives: %s uses the file table %d times, left as it is", name, found); return; }
        }

        imgFilesDef.setting = (int32_t)want;
        cdNamesDef.setting = (int32_t)want + 1;
        if (!Move(cdNamesDef)) return;                  // bigger name table: harmless alone
        if (!(imgFiles = Move(imgFilesDef))) return;
        imgCount = want;
        memcpy(cdFiles, (void*)table, kCdFilesVanilla * sizeof(void*));
        for (auto p : sites)
            if (!RepointAdrpAdd(p, (uintptr_t)cdFiles)) { LOG("ImgArchives: cannot write code"); abort(); }   // half-moved
        if (!SetCmp(openBound, want) || !SetCmp(dirBound, want - 1) || !SetCmp(initBound, want - 1)) { LOG("ImgArchives: cannot write code"); abort(); }
        Hook("_ZN10CStreaming14AddImageToListEPKcb", AddImageToList, &AddImageToList_orig);
        Hook("_ZN10CStreaming13InitImageListEv", InitImageList, &InitImageList_orig);
        LOG("ImgArchives: %u -> %u", kImgVanilla, want);
    }

    // ---- model ids (ModelIds) ----
    // Streaming ids are one space: models 0..19999, then the TXD slots at 20000, COL 25000, IPL 25255, DAT 25511,
    // IFP 25575, RRR 25755, SCM 26230, and four list heads at 26312..26315. CModelInfo::ms_modelInfoPtrs (a pointer per
    // model) and CStreaming::ms_aInfoForModel (a CStreamingInfo per id) are reached only through the GOT, so they move
    // like the arrays above, with ModelIds - 20000 more ids before the TXD slots. The game spells the bases as mov
    // constants in the functions below (taken from this build's code; each count is checked before anything is
    // written), plus a few byte offsets into ms_aInfoForModel. CStreamingInfo links are int16: all ids stay under
    // 32768. CStreaming::Save and Load keep 26316 entries, so saves stay compatible.
    int32_t modelIdsSetting = 0, colSlotsSetting = 0;
    struct MovSite { const char* function; int32_t value; uint8_t count; };
    const MovSite kMovSites[] =
    {
#include "modelids.inc"
    };

    struct Patch { uint32_t* p; uint32_t insn; };

    // a movz/movn (shift 0) as a 32-bit value; false for anything else
    bool MovValue(uint32_t i, int32_t* v)
    {
        if ((i & 0x1f800000) != 0x12800000 || (i >> 21 & 3)) return false;
        uint32_t opc = i >> 29 & 3, imm = i >> 5 & 0xffff;
        if (opc == 2) { *v = (int32_t)imm; return true; }
        if (opc == 0) { *v = ~(int32_t)imm; return true; }
        return false;
    }

    uint32_t EncodeMov(uint32_t old, int32_t v)     // v in [-65536, 65535]; keeps the register
    {
        uint32_t keep = old & 0x8000001f;
        return v >= 0 ? keep | 0x52800000 | (uint32_t)v << 5 : keep | 0x12800000 | (uint32_t)~v << 5;
    }

    bool IsMovk(uint32_t i, uint32_t rd, uint32_t hw) { return (i & 0x7f800000) == 0x72800000 && (i & 31) == rd && (i >> 21 & 3) == hw; }

    // whether a movk to the mov's register follows: the mov is then half of a bigger constant
    bool PartOfBigger(const uint32_t* f, size_t i, size_t n)
    {
        for (size_t j = i + 1; j < n && j <= i + 8; j++)
            if ((f[j] & 0x7f800000) == 0x72800000 && (f[j] & 31) == (f[i] & 31)) return true;
        return false;
    }

    uint32_t* Function(const char* name, size_t* n)
    {
        size_t size = 0;
        auto f = (uint32_t*)xdl_sym(g_game, name, &size);
        *n = size / 4;
        return f;
    }

    // every "mov wN, #value" of a function that isn't half of a bigger constant; exactly `count` of them
    template<class F> bool CollectMovs(std::vector<Patch>& out, const char* function, int32_t value, int count, F encode)
    {
        size_t n; auto f = Function(function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            int32_t v;
            if (!MovValue(f[i], &v) || v != value || PartOfBigger(f, i, n)) continue;
            out.push_back({ f + i, encode(f[i], v) });
            found++;
        }
        if (found != count) LOG("ModelIds: %s has %d of %d, expected %d", function, found, value, count);
        return found == count;
    }

    // "mov wN, #lo ... movk wN, #hi, lsl #16" pairs building one of `values` (each once), made to build value + add
    bool CollectPairs(std::vector<Patch>& out, const char* function, std::initializer_list<uint32_t> values, uint32_t add)
    {
        size_t n; auto f = Function(function, &n);
        size_t found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            if ((f[i] & 0x7fe00000) != 0x52800000) continue;     // movz, shift 0
            for (size_t j = i + 1; j < n && j <= i + 16; j++)
            {
                if (!IsMovk(f[j], f[i] & 31, 1)) continue;
                uint32_t v = (f[i] >> 5 & 0xffff) | (f[j] >> 5 & 0xffff) << 16;
                if (std::find(values.begin(), values.end(), v) == values.end()) break;
                v += add;
                out.push_back({ f + i, (f[i] & ~(0xffffu << 5)) | (v & 0xffff) << 5 });
                out.push_back({ f + j, (f[j] & ~(0xffffu << 5)) | (v >> 16) << 5 });
                found++;
                break;
            }
        }
        if (found != values.size()) LOG("ModelIds: %s has %zu of %zu offsets", function, found, values.size());
        return found == values.size();
    }

    // "add xA, xB, #hi, lsl #12" then "add xC, xA, #lo" or "ldrb wC, [xA, #lo]": an offset into ms_aInfoForModel past
    // the models, folded into two instructions; the one such pair of the function is moved by `add` bytes
    bool CollectFolded(std::vector<Patch>& out, const char* function, uint32_t add)
    {
        size_t n; auto f = Function(function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            uint32_t hi = f[i] >> 10 & 0xfff;
            if ((f[i] & 0xffc00000) != 0x91400000 || hi < 0x61 || hi > 0x80) continue;
            uint32_t a = f[i] & 31;
            for (size_t j = i + 1; j < n && j <= i + 4; j++)
            {
                bool addImm = (f[j] & 0xffc00000) == 0x91000000, ldrb = (f[j] & 0xffc00000) == 0x39400000;
                if (!(addImm || ldrb) || (f[j] >> 5 & 31) != a) continue;
                uint32_t total = (hi << 12) + (f[j] >> 10 & 0xfff) + add;
                if ((total >> 12) > 0xfff) return false;
                out.push_back({ f + i, (f[i] & ~(0xfffu << 10)) | (total >> 12) << 10 });
                out.push_back({ f + j, (f[j] & ~(0xfffu << 10)) | (total & 0xfff) << 10 });
                found++;
                break;
            }
        }
        if (found != 1) LOG("ModelIds: %s has %d folded offsets, expected 1", function, found);
        return found == 1;
    }

    // Init2 sets up the list heads' links: 32-bit stores of { int16 next, int16 prev } with one half -1
    bool CollectListHeads(std::vector<Patch>& out, int delta)
    {
        size_t n; auto f = Function("_ZN10CStreaming5Init2Ev", &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            if ((f[i] & 0xff800000) != 0x12800000) continue;     // movn w, any shift
            uint32_t hw = f[i] >> 21 & 3, half = ~(f[i] >> 5) & 0xffff;
            if (hw > 1 || half < kStreamIdsVanilla - 4 || half >= kStreamIdsVanilla) continue;
            out.push_back({ f + i, (f[i] & ~(0xffffu << 5)) | (~(half + delta) & 0xffff) << 5 });
            found++;
        }
        if (found != 4) LOG("ModelIds: Init2 has %d list head links, expected 4", found);
        return found == 4;
    }

    // CModelInfoAccelerator keeps a uint16 model id per DFF entry of every IMG directory in a 41100 byte array (20550
    // ids) without a bound check; map mods have far more. Its count is a uint16, so 128 KB always holds it.
    bool CollectAccelerator(std::vector<Patch>& out)
    {
        auto lsl16 = [](uint32_t old, int32_t) { return (old & 0x8000001f) | 0x52a00000 | 2u << 5; };    // mov wN, #0x20000
        return CollectMovs(out, "_ZN21CModelInfoAccelerator5BeginEPc", 41100, 3, lsl16) &&
               CollectMovs(out, "_ZN21CModelInfoAccelerator17AllocModelInfoIdsEv", 41100, 2, lsl16) &&
               CollectMovs(out, "_ZN21CModelInfoAccelerator3EndEPc", 41100, 1, lsl16);
    }

    // ---- collision slots (ColSlots) ----
    // CColStore keeps 255 slots (one per COL file; the stock map uses 252) in a pool CColStore::Initialise makes, and
    // walks them in loops bounded by "cmp xN, #0xff". Each CColModel names its slot in a byte (+0x28, then a flags
    // byte, then 6 bytes of padding before its data pointer), as does each entry of the collision cache (CColAccel,
    // 48 bytes: model id at +0x28, slot +0x2c, flag +0x2d). Those bytes become halfwords in the padding (+0x2a, and
    // +0x2e in the cache): each ldrb/strb of them is the same-size ldrh/strh, and the two "and #0xff" of the slot
    // number become #0xffff. COL streaming ids are 25000 + slot, so everything after them (IPL ...) moves up.
    struct Widen { const char* function; uint32_t from, to; int count; bool colModelBase; };
    const Widen kColWiden[] =
    {
        { "_ZN9CColModelC2Ev", 0x28, 0x2a, 1, false },
        { "_ZN11CFileLoader17LoadCollisionFileEPhjh", 0x28, 0x2a, 1, false },
        { "_ZN11CFileLoader17LoadCollisionFileEPKch", 0x28, 0x2a, 1, false },
        { "_ZN11CFileLoader26LoadCollisionFileFirstTimeEPhjh", 0x28, 0x2a, 1, false },
        { "_ZN9CColStore13RemoveColSlotEi", 0x28, 0x2a, 1, true },      // its other ldrb #0x28 is the slot's loaded flag
        { "_ZN9CColStore9RemoveColEi", 0x28, 0x2a, 1, true },
        { "_ZN11CFileLoader18LoadObjectInstanceEP19CFileObjectInstancePKc", 0x28, 0x2a, 2, false },  // grows the slot's area
        { "_ZN7CObject4InitEv", 0x28, 0x2a, 1, true },
        { "_ZN7CObjectD2Ev", 0x28, 0x2a, 1, true },
        { "_ZN9CColAccel11addCacheColEiRK9CColModel", 0x28, 0x2a, 1, false },
        { "_ZN9CColAccel11addCacheColEiRK9CColModel", 0x2c, 0x2e, 1, false },
        { "_ZN9CColAccel12cacheLoadColEv", 0x28, 0x2a, 1, false },
        { "_ZN9CColAccel12cacheLoadColEv", 0x2c, 0x2e, 2, false },
    };
    struct SlotCmp { const char* function; uint32_t value; int count; };
    const SlotCmp kColCmps[] =
    {
        { "_ZN9CColStore8ShutdownEv", 0xff, 1 },
        { "_ZN9CColStore13LoadCollisionE7CVectorb", 0xff, 1 },
        { "_ZN9CColStore25EnsureCollisionIsInMemoryERK7CVector", 0xff, 1 },
        { "_ZN9CColStore16RequestCollisionERK7CVectori", 0xff, 1 },
        { "_ZN9CColStore18HasCollisionLoadedERK7CVectori", 0xff, 2 },
        { "_ZN9CColStore18HasCollisionLoadedERK7CVectori", 0xfe, 1 },
        { "_ZN9CColStore18RemoveAllCollisionEv", 0xff, 1 },
        { "_ZN9CColStore20LoadAllBoundingBoxesEv", 0xff, 1 },
        { "_ZN9CColStore16LoadAllCollisionEv", 0xff, 1 },
        { "_ZN9CColStore24BoundingBoxesPostProcessEv", 0xff, 1 },
        { "_ZN10CStreaming21ConvertBufferToObjectEPcii", 0xfe, 1 },     // id - 25000 <= 254: a COL file
    };

    // ldrb/strb (unsigned offset) at `from` -> ldrh/strh at `to`; with colModelBase only those whose base register was
    // loaded from +0x30 (CBaseModelInfo's CColModel pointer) in the 4 instructions before
    bool CollectWiden(std::vector<Patch>& out, const Widen& w)
    {
        size_t n; auto f = Function(w.function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            uint32_t op = f[i] & 0xffc00000;
            if ((op != 0x39400000 && op != 0x39000000) || (f[i] >> 10 & 0xfff) != w.from) continue;
            uint32_t base = f[i] >> 5 & 31;
            if (w.colModelBase)
            {
                bool ok = false;
                for (size_t j = i >= 4 ? i - 4 : 0; j < i; j++)
                    ok |= (f[j] & 0xffc00000) == 0xf9400000 && (f[j] & 31) == base && (f[j] >> 10 & 0xfff) == 0x30 / 8;
                if (!ok) continue;
            }
            out.push_back({ f + i, (op | 0x40000000) | (w.to / 2) << 10 | (f[i] & 0x3ff) });
            found++;
        }
        if (found != w.count) LOG("ColSlots: %s has %d byte accesses at +0x%x, expected %d", w.function, found, w.from, w.count);
        return found == w.count;
    }

    // "and xD/wD, xN/wN, #0xff" -> #0xffff (logical immediate: imms 7 -> 15) on the first of `count` such masks, the
    // slot's (LoadCollisionFile's second masks a bool)
    bool CollectMask(std::vector<Patch>& out, const char* function, int count)
    {
        size_t n; auto f = Function(function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
            if ((f[i] & 0x7f800000) == 0x12000000 && (f[i] >> 16 & 0x3f) == 0 && (f[i] >> 10 & 0x3f) == 7
                && (f[i] >> 22 & 1) == f[i] >> 31)     // N = sf: 0xff in a 32- or 64-bit register
                if (!found++) out.push_back({ f + i, (f[i] & ~(0x3fu << 10)) | 15u << 10 });
        if (found != count) LOG("ColSlots: %s has %d byte masks, expected %d", function, found, count);
        return found == count;
    }

    // "cmp xN/wN, #value" -> #value + add
    bool CollectCmp(std::vector<Patch>& out, const SlotCmp& c, uint32_t add)
    {
        size_t n; auto f = Function(c.function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
            if ((f[i] & 0x7fc0001f) == 0x7100001f && (f[i] >> 10 & 0xfff) == c.value)
            {
                out.push_back({ f + i, (f[i] & ~(0xfffu << 10)) | (c.value + add) << 10 });
                found++;
            }
        if (found != c.count) LOG("ColSlots: %s has %d of cmp #0x%x, expected %d", c.function, found, c.value, c.count);
        return found == c.count;
    }

    // after CColStore::Initialise made its 255 slots (slot 0, "generic", in use), the pool gets colSlots
    void (*ColInit_orig)();
    void ColInit()
    {
        ColInit_orig();
        auto var = (CPool**)xdl_sym(g_game, "_ZN9CColStore11ms_pColPoolE", nullptr);
        CPool* pool = var ? *var : nullptr;
        if (!pool || pool->size != kColSlotsVanilla || pool->size >= colSlots) return;
        auto objects = new uint8_t[(size_t)colSlots * 44];
        auto flags = new uint8_t[colSlots];
        memcpy(objects, pool->objects, (size_t)pool->size * 44);
        memcpy(flags, pool->flags, pool->size);
        memset(flags + pool->size, 0x80, colSlots - pool->size);
        delete[] pool->objects;
        delete[] pool->flags;
        pool->objects = objects;
        pool->flags = flags;
        pool->size = colSlots;
    }

    void SetupModelIds()
    {
        std::vector<Patch> accel;
        if (CollectAccelerator(accel))
            for (auto& p : accel) WriteCode(p.p, &p.insn, 1);
        else
            LOG("Model accelerator: code changed, left as it is");

        // Loops the compiler unrolled step through the arrays 2 or more at a time down to exactly 0 (LoadScene: 2 per
        // turn over all 26,316 streaming ids): steps of 32 keep every count's remainder as the game's.
        // ColSlots first: its extra ids come out of ModelIds' room.
        int cols = colSlotsSetting < 0 ? kColSlotsCeiling : std::min(colSlotsSetting, kColSlotsCeiling);
        int cdelta = cols > kColSlotsVanilla ? std::min((cols - kColSlotsVanilla + 31) & ~31, kColSlotsCeiling - kColSlotsVanilla) : 0;
        int ceiling = kModelIdsCeiling - cdelta;
        int want = modelIdsSetting == 0 ? kModelIdsVanilla : modelIdsSetting < 0 ? ceiling : std::min(modelIdsSetting, ceiling);
        if (modelIdsSetting > ceiling) LOG("ModelIds: %d asked, %d fit beside ColSlots", modelIdsSetting, ceiling);
        int delta = std::max(0, (want - kModelIdsVanilla) & ~31);
        want = kModelIdsVanilla + delta;
        int total = delta + cdelta;      // ids after the COL slots move up by both
        if (total <= 0) return;
        std::vector<Patch> code;
        bool ok = true;
        for (auto& s : kMovSites)
        {
            int add = std::abs(s.value) >= 25254 ? total : delta;      // 25254: the last COL id, IPL base - 1
            ok &= CollectMovs(code, s.function, s.value, s.count,
                              [add](uint32_t old, int32_t v) { return EncodeMov(old, v < 0 ? v - add : v + add); });
        }
        ok = ok && CollectPairs(code, "_ZN10CStreaming5Init2Ev", { 400016 }, delta * 20)
                && CollectPairs(code, "_ZN10CStreaming5Init2Ev", { 526240, 526260, 526280, 526300 }, total * 20)
                && CollectPairs(code, "_ZN10CModelInfo10InitialiseEv", { 160000 }, delta * 8)
                && CollectListHeads(code, total);
        for (auto f : { "_ZN9CIplStore8ShutdownEv", "_ZN9CIplStore13RemoveAllIplsEv", "_ZN9CIplStore21EnsureIplsAreInMemoryERK7CVector",
                        "_ZN17CScriptsForBrains41HasAttractorScriptBrainWithThisNameLoadedEPKc",
                        "_ZN14CRunningScript25ProcessCommands2200To2299Ei" })
            ok = ok && CollectFolded(code, f, total * 20);
        for (auto f : { "_ZN9CColStore25EnsureCollisionIsInMemoryERK7CVector", "_ZN9CColStore18RemoveAllCollisionEv" })
            ok = ok && CollectFolded(code, f, delta * 20);
        if (cdelta)
        {
            for (auto& w : kColWiden) ok = ok && CollectWiden(code, w);
            for (auto& c : kColCmps) ok = ok && CollectCmp(code, c, cdelta);
            ok = ok && CollectMask(code, "_ZN11CFileLoader17LoadCollisionFileEPhjh", 2)
                    && CollectMask(code, "_ZN11CFileLoader26LoadCollisionFileFirstTimeEPhjh", 1);
        }
        if (!ok) { LOG("ModelIds/ColSlots: code changed, left at %d model ids, %d COL slots", kModelIdsVanilla, kColSlotsVanilla); return; }

        ArrayDef ptrs { "ModelIds", "_ZN10CModelInfo16ms_modelInfoPtrsE", 8, kModelIdsVanilla, (uint32_t)want, want };
        ArrayDef infos { "ModelIds (streaming)", "_ZN10CStreaming16ms_aInfoForModelE", 20, kStreamIdsVanilla,
                         (uint32_t)(kStreamIdsVanilla + total), kStreamIdsVanilla + total };
        if ((delta && !Move(ptrs)) || !Move(infos)) return;      // a bigger array alone is harmless
        for (auto& p : code)
            if (!WriteCode(p.p, &p.insn, 1)) { LOG("ModelIds: cannot write code"); abort(); }   // half done
        modelIds = want;
        colSlots = kColSlotsVanilla + cdelta;
        colDelta = cdelta;
        LOG("ModelIds: %d -> %d, ColSlots: %d -> %d (%zu code sites); TXD ids start at %d", kModelIdsVanilla, want,
            kColSlotsVanilla, colSlots, code.size(), want);
    }

    // ---- world size (WorldSize) ----
    // The world is 120 x 120 sectors of 50 units (+-3000), CWorld::ms_aSectors, reached only through the GOT. About
    // 70 functions turn a position into a sector inline: clamp to +-3000 (CEntity::Add/Remove), divide by 50, add 60.0,
    // clamp to 0..119, row * 120 (as "lsl #7; sub, lsl #3"), and loop over all 14400. The sectors stay 50 units and the
    // grid grows to a power of two N (256, 512 or 1024), which keeps each of those an instruction of the same shape:
    // N - 1, N, N * N (as N * N >> 16, shifted 16), 2^(k+1) - 2^k, N / 2.0. The sites were taken from this build (the
    // 60.0 ones by following the value from the division to the add); each count is checked before writing.
    // The LOD grid (30 x 30 of 200, ms_aLodPtrLists) keeps its 30 cells, made big enough to cover the world.
    // The collision, IPL and entry-exit quadtrees share one +-3000 rectangle in rodata, which grows too (the collision
    // and IPL trees one level deeper); so does the RenderWare world's box (+-10000).
    // Not covered here: paths, water, radar, zones, weather and time cycle boxes keep the old area.
    int32_t worldSetting = 0;
    enum WorldKind : uint8_t { kMov77, kCmp77, kStride, kMov78, kCmp78, kMovi77, kMvniF0, kMvni78, kSub3c, kSub3b, kMov3840,
                               kF60, kF200, kF100 };
    struct WorldSite { const char* function; WorldKind kind; uint8_t count; uint64_t mask; };
    const WorldSite kWorldSites[] =
    {
#include "worldsize.inc"
    };

    // a movz whose register is not completed by a movk before it is set again
    bool Alone(const uint32_t* f, size_t i, size_t n)
    {
        for (size_t j = i + 1; j < n && j <= i + 8; j++)
        {
            if ((f[j] & 31) != (f[i] & 31)) continue;
            if ((f[j] & 0x7f800000) == 0x72800000) return false;      // movk
            if ((f[j] & 0x1f800000) == 0x12800000) return true;       // movz/movn
        }
        return true;
    }

    uint32_t FloatBits(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }

    // every instruction of a function matching `kind`, as (index, index of a second instruction or SIZE_MAX)
    std::vector<std::pair<size_t, size_t>> FindWorld(const uint32_t* f, size_t n, WorldKind kind)
    {
        std::vector<std::pair<size_t, size_t>> r;
        auto movz = [&](size_t i, uint32_t hw, uint32_t imm) {
            return (f[i] & 0x7fe00000) == (0x52800000 | hw << 21) && (f[i] >> 5 & 0xffff) == imm && Alone(f, i, n); };
        for (size_t i = 0; i < n; i++)
        {
            uint32_t w = f[i], imm12 = w >> 10 & 0xfff, imm8 = (w >> 16 & 7) << 5 | (w >> 5 & 31);
            bool cmp = (w & 0x7f80001f) == 0x7100001f, sub = (w & 0x7fc00000) == 0x51000000;
            bool vimm = (w & 0x9ff8fc00) == 0x0f000400, mvni = vimm && (w >> 29 & 1);
            bool hit = false;
            switch (kind)
            {
                case kMov77: hit = movz(i, 0, 0x77); break;
                case kMov78: hit = movz(i, 0, 0x78); break;
                case kMov3840: hit = movz(i, 0, 0x3840); break;
                case kCmp77: hit = cmp && imm12 == 0x77; break;
                case kCmp78: hit = cmp && imm12 == 0x78; break;
                case kSub3c: hit = sub && imm12 == 0x3c; break;
                case kSub3b: hit = sub && imm12 == 0x3b; break;
                case kMovi77: hit = vimm && !mvni && imm8 == 0x77; break;
                case kMvni78: hit = mvni && imm8 == 0x78; break;
                case kMvniF0: hit = mvni && imm8 == 0xf0; break;
                case kF60: hit = movz(i, 1, 0x4270); break;
                case kF200: hit = movz(i, 1, 0x4348); break;
                case kF100: hit = movz(i, 1, 0x42c8); break;
                case kStride:
                {
                    // lsl wT, wS, #7 (ubfm #25, #24; x: #57, #56), then sub wU, wT, wS, lsl #3
                    bool lsl7 = (w & 0xfffffc00) == (0x53000000 | 25 << 16 | 24 << 10) ||
                                (w & 0xfffffc00) == (0xd3400000 | 57 << 16 | 56 << 10);
                    if (!lsl7) break;
                    for (size_t j = i + 1; j < n && j <= i + 8; j++)
                        if ((f[j] & 0x7fe0fc00) == (0x4b000000 | 3 << 10) && (f[j] >> 5 & 31) == (w & 31) && (f[j] >> 16 & 31) == (w >> 5 & 31))
                        { r.push_back({ i, j }); break; }
                    break;
                }
            }
            if (hit) r.push_back({ i, SIZE_MAX });
        }
        return r;
    }

    // the "adrp xN; ... ldr qM, [xN, #off]" literal of a function holding `want`, or null
    float* FindQuadLiteral(const char* function, const float (&want)[4])
    {
        size_t n; auto f = Function(function, &n);
        for (size_t i = 0; f && i < n; i++)
        {
            if ((f[i] & 0xffc00000) != 0x3dc00000) continue;        // ldr q, [x, #imm*16]
            uint32_t rn = f[i] >> 5 & 31;
            for (size_t j = i; j-- > 0 && j + 12 > i;)
            {
                if ((f[j] & 0x9f00001f) != (0x90000000 | rn)) continue;
                int64_t pages = (int64_t)((((f[j] >> 5) & 0x7ffff) << 2) | ((f[j] >> 29) & 3)) << 43 >> 43;
                auto p = (float*)(((uintptr_t)(f + j) & ~(uintptr_t)0xfff) + (pages << 12) + (f[i] >> 10 & 0xfff) * 16);
                if (!memcmp(p, want, 16)) return p;
                break;
            }
        }
        return nullptr;
    }

    // "mov wN, #lo ... movk wN, #hi, lsl #16" building `from` (exactly once), made to build `to`
    bool CollectPair(std::vector<Patch>& out, const char* function, uint32_t from, uint32_t to, int expect = 1)
    {
        size_t n; auto f = Function(function, &n);
        int found = 0;
        for (size_t i = 0; f && i < n; i++)
        {
            if ((f[i] & 0x7fe00000) != 0x52800000 || (f[i] >> 5 & 0xffff) != (from & 0xffff)) continue;
            for (size_t j = i + 1; j < n && j <= i + 16; j++)
            {
                if (!IsMovk(f[j], f[i] & 31, 1)) continue;
                if ((f[j] >> 5 & 0xffff) == from >> 16)
                {
                    out.push_back({ f + i, (f[i] & ~(0xffffu << 5)) | (to & 0xffff) << 5 });
                    out.push_back({ f + j, (f[j] & ~(0xffffu << 5)) | (to >> 16) << 5 });
                    found++;
                }
                break;
            }
        }
        if (found != expect) LOG("%s builds %08x %d times, expected %d", function, from, found, expect);
        return found == expect;
    }

    void SetupWorld()
    {
        if (worldSetting == 0) return;
        int k = worldSetting < 0 || worldSetting > 25600 ? 10 : worldSetting > 12800 ? 9 : 8;    // sectors per side 2^k
        uint32_t N = 1u << k;
        float half = N * 25.0f;                                     // +-world edge, 50 units a sector
        // LOD cells: 30 of them covering the world, a float the single "mov w, #imm, lsl #16" can hold, as is its half
        float lod = std::ceil(2 * half / 30);
        while ((FloatBits(lod) & 0xffff) || (FloatBits(lod / 2) & 0xffff)) lod = std::nextafter(lod, INFINITY);

        std::vector<Patch> code;
        bool ok = true;
        for (auto& s : kWorldSites)
        {
            size_t n; auto f = Function(s.function, &n);
            auto hits = f ? FindWorld(f, n, s.kind) : std::vector<std::pair<size_t, size_t>>{};
            if (hits.size() != s.count) { LOG("WorldSize: %s kind %d found %zu, expected %u", s.function, s.kind, hits.size(), s.count); ok = false; continue; }
            for (size_t h = 0; h < hits.size(); h++)
            {
                if (s.mask && !(s.mask >> h & 1)) continue;
                uint32_t* p = f + hits[h].first;
                uint32_t w = *p, imm16 = 0xffffu << 5, imm12 = 0xfffu << 10;
                auto vimm = [&](uint32_t cmode, uint32_t v) { return (w & ~(7u << 16 | 0xfu << 12 | 31u << 5)) | (v >> 5) << 16 | cmode << 12 | (v & 31) << 5; };
                switch (s.kind)
                {
                    case kMov77: code.push_back({ p, (w & ~imm16) | (N - 1) << 5 }); break;
                    case kMov78: code.push_back({ p, (w & ~imm16) | N << 5 }); break;
                    case kMov3840: code.push_back({ p, (w & 0x8000001f) | 0x52a00000 | (N * N >> 16) << 5 }); break;
                    case kCmp77: code.push_back({ p, (w & ~imm12) | (N - 1) << 10 }); break;
                    case kCmp78: code.push_back({ p, (w & ~imm12) | N << 10 }); break;
                    case kSub3c: code.push_back({ p, (w & ~imm12) | (N / 2) << 10 }); break;
                    case kSub3b: code.push_back({ p, (w & ~imm12) | (N / 2 - 1) << 10 }); break;
                    case kMovi77: code.push_back({ p, vimm(0xc, N / 256 - 1) }); break;      // MSL #8: (v << 8) | 0xff
                    case kMvni78: code.push_back({ p, vimm(0x2, N >> 8) }); break;           // LSL #8: ~(v << 8)
                    case kMvniF0: code.push_back({ p, vimm(0x2, 2 * N >> 8) }); break;
                    case kF60: code.push_back({ p, (w & ~imm16) | (FloatBits(N / 2.0f) >> 16) << 5 }); break;
                    case kF200: code.push_back({ p, (w & ~imm16) | (FloatBits(lod) >> 16) << 5 }); break;
                    case kF100: code.push_back({ p, (w & ~imm16) | (FloatBits(lod / 2) >> 16) << 5 }); break;
                    case kStride:
                    {
                        uint32_t* q = f + hits[h].second;
                        bool x = w >> 31;
                        uint32_t bits = x ? 64 : 32, s1 = k + 1;
                        code.push_back({ p, (w & 0xffc003ff) | ((bits - s1) % bits) << 16 | (bits - 1 - s1) << 10 });
                        code.push_back({ q, (*q & ~(0x3fu << 10)) | (uint32_t)k << 10 });
                        break;
                    }
                }
            }
        }
        for (auto f : { "_ZN7CEntity3AddERK5CRect", "_ZN7CEntity6RemoveEv" })
            ok = ok && CollectPair(code, f, FloatBits(-3000), FloatBits(-half)) && CollectPair(code, f, FloatBits(3000), FloatBits(half))
                    && CollectPair(code, f, FloatBits(2999), FloatBits(half - 1));
        ok = ok && CollectPair(code, "_ZN5CGame20InitialiseRenderWareEv", FloatBits(-10000), FloatBits(-half));
        const float rect[4] = { -3000, 3000, 3000, -3000 }, box[4] = { 10000, 10000, 10000, -10000 };
        float* quad = FindQuadLiteral("_ZN9CColStore10InitialiseEv", rect);
        float* rw = FindQuadLiteral("_ZN5CGame20InitialiseRenderWareEv", box);
        if (!quad || !rw || FindQuadLiteral("_ZN9CIplStore10InitialiseEv", rect) != quad) ok = false;
        for (auto f : { "_ZN9CColStore10InitialiseEv", "_ZN9CIplStore10InitialiseEv" })
        {
            size_t n; auto p = Function(f, &n);
            int found = 0;
            for (size_t i = 0; p && i < n; i++)
                if (p[i] == 0x52800062) { code.push_back({ p + i, 0x52800062u + (uint32_t)(k - 6) * 0x20 }); found++; }   // mov w2, #3: depth 3 + (k - 6)
            if (found != 1) { LOG("WorldSize: %s quadtree depth not found", f); ok = false; }
        }
        if (!ok) { LOG("WorldSize: code changed, left at 6000"); return; }

        ArrayDef sectors { "WorldSize", "_ZN6CWorld11ms_aSectorsE", 16, 120 * 120, N * N, (int32_t)(N * N) };
        if (!Move(sectors)) return;
        for (auto& p : code)
            if (!WriteCode(p.p, &p.insn, 1)) { LOG("WorldSize: cannot write code"); abort(); }
        const float bigRect[4] = { -half, half, half, -half }, bigBox[4] = { half, half, 10000, -half };
        if (!WriteCode((uint32_t*)quad, (const uint32_t*)bigRect, 4) || !WriteCode((uint32_t*)rw, (const uint32_t*)bigBox, 4))
        { LOG("WorldSize: cannot write code"); abort(); }
        LOG("WorldSize: 6000 -> %.0f (%u x %u sectors of 50, LOD cells of %.0f; %zu code sites)", 2 * half, N, N, lod, code.size());
    }

    // ---- paths (Paths) ----
    // Loads fastman92's FLA4 path format (Project Eagle's paths.img: nodes0..4095.dat, 64 x 64 areas of 750 from
    // -24000; path nodes of 44 bytes, the game's 28 + int32 x, y, z + 4; car path nodes of 24, the game's 14 + 2 +
    // int32 x, y; car path links of 4, id and area) into the game's own structures, which can't hold it as they are:
    //  - coordinates are int16 eighths (+-4096). x and y become whole units (+-32767) in every decode and encode,
    //    listed in src/paths.inc (each fixed-point convert followed back to the field it reads); heights stay eighths.
    //  - ThePaths has arrays for 64 areas (+8 interiors) at fixed offsets. The areas stay 8 x 8 but as large as the
    //    data needs, a multiple of 750 so each FLA area falls in one (3750 for Project Eagle), by changing CPathFind's
    //    region constants (3000, 750). All areas stay loaded (about 20 MB for Project Eagle); the game's path area
    //    streaming does nothing.
    //  - a node's links start at a signed 16-bit index: an area with more than 32767 links gets its link arrays
    //    pointed at their middle and the indices stored 32768 lower.
    //  - car path (navi) addresses are 16 bits, 6 of area and 10 of node, so 1024 an area and 65536 in all (Project
    //    Eagle has 151,470, up to 1,781 an area). The 64 areas' car path arrays become 64 chunks of 1024 of one table.
    //    The FLA areas within 3 of the player's have chunks, and the link entries naming their car path nodes are
    //    written as they come and go (others name an empty entry). The code uses an address's area part only to index
    //    that table and to check that the area has nodes, which all have.
    // Road blocks (roadblox.dat names vanilla nodes) are switched off.
    char pathsSetting[64] = "";
    enum PathKind : uint8_t { kDecode, kEncode, k3000, kM3000, k750 };
    struct PathSite { const char* function; PathKind kind; uint8_t count; uint64_t mask; };
    const PathSite kPathSites[] =
    {
#include "paths.inc"
    };

    namespace Paths
    {
        constexpr int kFlaCell = 750, kFlaCells = 64, kFlaOrigin = -24000, kNode = 40, kNavi = 14, kDynamic = 192;
        constexpr int kRadius = 3, kKeep = 4;                  // FLA areas around the player with car path nodes
        constexpr uint16_t kEmpty = 0xffff;                    // chunk 63's last entry, never used
        // ThePaths fields, checked against CPathFind::LoadPathFindData
        constexpr int kNodes = 0x1008, kNavis = 0x1248, kLinks = 0x1488, kLengths = 0x16c8, kInters = 0x1908,
                      kNaviLinks = 0x1b48, kNumNodes = 0x1fc8, kNumVeh = 0x20e8, kNumPed = 0x2208, kNumNavi = 0x2328,
                      kNumLinks = 0x2448, kDyn1 = 0x2568, kDyn2 = 0x3568;
        struct CVector { float x, y, z; };
        struct Area { uint8_t* nodes; uint32_t* links; uint8_t *lengths, *inters; uint16_t* naviLinks; int total, veh, links_, bias; };
        struct NaviRef { uint16_t* slot; uint16_t local; };
        Area areas[64];
        // allocated in Build: a global with a constructor would run after OpenLAInit, which reads the settings tables
        std::vector<uint8_t>* cellNavi;                        // converted car path nodes, kNavi bytes each
        std::vector<NaviRef>* cellRefs;                        // link entries naming them
        int8_t cellChunk[kFlaCells * kFlaCells][2];
        int chunkCell[64], chunkUsed[64];
        uint8_t* pool;
        uint8_t* thePaths;
        bool full;
        int regionSize, regionOrigin;
        int lastCx = INT32_MIN, lastCy;
        void** playerPed;
        CVector (*findPlayerCoors)(int);

        void EmptyEntry(uint8_t* p) { memset(p, 0, kNavi); int16_t far = -32768; memcpy(p, &far, 2); memcpy(p + 2, &far, 2); }

        int16_t Unit(int32_t eighths) { return (int16_t)std::max(-32768, std::min(32767, (int)lround(eighths / 8.0))); }

        bool Build(const char* file)
        {
            FILE* f = fopen(file, "rb");
            if (!f) { LOG("Paths: cannot open %s", file); return false; }
            fseek(f, 0, SEEK_END);
            std::vector<uint8_t> img(ftell(f));
            fseek(f, 0, SEEK_SET);
            bool read = fread(img.data(), 1, img.size(), f) == img.size();
            fclose(f);
            auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, &img[o], 4); return v; };
            auto u16 = [&](size_t o) { uint16_t v; memcpy(&v, &img[o], 2); return v; };
            if (!read || img.size() < 8 || memcmp(img.data(), "VER2", 4) || 8 + 32ull * u32(4) > img.size())
            { LOG("Paths: %s is not a version 2 IMG", file); return false; }

            constexpr int kCount = kFlaCells * kFlaCells;
            cellNavi = new std::vector<uint8_t>[kCount];
            cellRefs = new std::vector<NaviRef>[kCount];
            struct Cell { size_t at; int n, v, nv, l; size_t navi, links, naviLinks, lengths, inters; };
            std::vector<Cell> cell(kCount, Cell{});
            for (uint32_t i = 0, n = u32(4); i < n; i++)
            {
                size_t e = 8 + 32ull * i;
                char name[25] = {};
                memcpy(name, &img[e + 8], 24);
                int a, len;
                if (sscanf(name, "%*[nN]%*[oO]%*[dD]%*[eE]%*[sS]%d.%*[dD]%*[aA]%*[tT]%n", &a, &len) < 1 || a < 0 || a >= kCount) continue;
                size_t at = u32(e) * 2048ull, size = (u16(e + 4) ? u16(e + 4) : u16(e + 6)) * 2048ull;
                if (at + 28 > img.size() || at + size > img.size() || u32(at) != 0xffffffff || memcmp(&img[at + 4], "FLA4", 4))
                { LOG("Paths: %s is not FLA4", name); return false; }
                Cell& c = cell[a];
                c = { at, (int)u32(at + 8), (int)u32(at + 12), (int)u32(at + 20), (int)u32(at + 24) };
                c.navi = at + 28 + 44ull * c.n;
                c.links = c.navi + 24ull * c.nv;
                c.naviLinks = c.links + 4ull * c.l + 4 * kDynamic;
                c.lengths = c.naviLinks + 4ull * c.l;
                c.inters = c.lengths + c.l + kDynamic;
                if (c.v > c.n || c.inters + c.l > at + size || c.nv > 2048) { LOG("Paths: %s is damaged", name); return false; }
            }

            // the 8 x 8 areas: k FLA areas a side, from FLA area j, on both axes (the code shares one constant)
            int lo = kFlaCells, hi = -1;
            for (int a = 0; a < kCount; a++)
                if (cell[a].n) lo = std::min({ lo, a % kFlaCells, a / kFlaCells }), hi = std::max({ hi, a % kFlaCells, a / kFlaCells });
            if (hi < 0) { LOG("Paths: no nodes in %s", file); return false; }
            int k = (hi - lo + 8) / 8, j = lo;
            auto areaOf = [&](int a) { return (a % kFlaCells - j) / k + 8 * ((a / kFlaCells - j) / k); };
            std::vector<int> base(kCount);                     // a FLA area's first vehicle node; its ped nodes follow the area's vehicle nodes
            std::vector<int> pedBase(kCount);
            for (int A = 0; A < 64; A++)
            {
                int veh = 0, all = 0, links = 0;
                for (int a = 0; a < kCount; a++) if (cell[a].n && areaOf(a) == A) base[a] = veh, veh += cell[a].v, links += cell[a].l;
                all = veh;
                for (int a = 0; a < kCount; a++) if (cell[a].n && areaOf(a) == A) pedBase[a] = all, all += cell[a].n - cell[a].v;
                if (all > 32767 || links + kDynamic > 65536) { LOG("Paths: area %d has %d nodes and %d links, too many", A, all, links); return false; }
                areas[A] = { (uint8_t*)calloc(std::max(all, 1), kNode), nullptr, nullptr, nullptr, nullptr, all, veh, links,
                             links + kDynamic > 32768 ? 32768 : 0 };
                Area& r = areas[A];
                r.links = (uint32_t*)malloc(4 * (links + kDynamic));
                std::fill(r.links, r.links + links + kDynamic, 0x0000ffffu);
                r.lengths = (uint8_t*)calloc(links + kDynamic, 1);
                r.inters = (uint8_t*)calloc(links + kDynamic, 1);
                r.naviLinks = (uint16_t*)malloc(2 * (links + kDynamic));
                std::fill(r.naviLinks, r.naviLinks + links + kDynamic, kEmpty);
            }
            auto map = [&](uint32_t address, uint32_t& out) {          // FLA (area, node) to ours
                uint32_t a = address & 0xffff, n = address >> 16;
                if (a >= (uint32_t)kCount || n >= (uint32_t)cell[a].n) return false;
                out = areaOf(a) | (uint32_t)((int)n < cell[a].v ? base[a] + n : pedBase[a] + n - cell[a].v) << 16;
                return true;
            };

            int bad = 0;
            std::vector<int> cursor(64);
            for (int a = 0; a < kCount; a++)
            {
                const Cell& c = cell[a];
                Area& r = areas[c.n ? areaOf(a) : 0];
                for (int n = 0; n < c.n; n++)
                {
                    const uint8_t* src = &img[c.at + 28 + 44ull * n];
                    uint32_t self; map(a | (uint32_t)n << 16, self);
                    uint8_t* dst = r.nodes + kNode * (self >> 16);
                    int32_t x, y, z; uint32_t flags; int16_t first;
                    memcpy(&x, src + 28, 4); memcpy(&y, src + 32, 4); memcpy(&z, src + 36, 4); memcpy(&flags, src + 24, 4);
                    memcpy(&first, src + 16, 2);
                    int16_t v[3] = { Unit(x), Unit(y), (int16_t)std::max(-32768, std::min(32767, z)) };
                    int at = cursor[self & 0xffff], count = flags & 0xf;
                    int16_t stored = (int16_t)(at - r.bias);
                    uint16_t area = self & 0xffff, id = self >> 16;
                    memcpy(dst + 0x10, v, 6);
                    memcpy(dst + 0x16, src + 14, 2);
                    memcpy(dst + 0x18, &stored, 2);
                    memcpy(dst + 0x1a, &area, 2);
                    memcpy(dst + 0x1c, &id, 2);
                    dst[0x1e] = src[22];
                    dst[0x1f] = src[23];
                    flags = (flags & ~0x100u) | ((flags << 3) & 0x100);   // as CPathFind::LoadPathFindData does
                    memcpy(dst + 0x20, &flags, 4);
                    for (int l = first; l < first + count; l++, at++)
                    {
                        if (l < 0 || l >= c.l) { bad++; continue; }
                        uint32_t to = 0x0000ffff;
                        if (!map(u32(c.links + 4ull * l), to)) bad++;
                        r.links[at] = to;
                        r.lengths[at] = img[c.lengths + l];
                        r.inters[at] = img[c.inters + l];
                        uint32_t nl = u32(c.naviLinks + 4ull * l), na = nl >> 16, ni = nl & 0xffff;
                        if (na < (uint32_t)kCount && ni < (uint32_t)cell[na].nv) cellRefs[na].push_back({ &r.naviLinks[at], (uint16_t)ni });
                    }
                    cursor[self & 0xffff] = at;
                }
                for (int i = 0; i < c.nv; i++)
                {
                    const uint8_t* src = &img[c.navi + 24ull * i];
                    uint8_t out[kNavi];
                    memcpy(out, src, kNavi);
                    int32_t x, y; memcpy(&x, src + 16, 4); memcpy(&y, src + 20, 4);
                    int16_t v[2] = { Unit(x), Unit(y) };
                    memcpy(out, v, 4);
                    uint32_t node; memcpy(&node, src + 4, 4);
                    if (map(node, node)) memcpy(out + 4, &node, 4); else bad++;
                    cellNavi[a].insert(cellNavi[a].end(), out, out + kNavi);
                }
            }
            pool = (uint8_t*)malloc(64 * 1024 * kNavi);
            for (int i = 0; i < 64 * 1024; i++) EmptyEntry(pool + i * kNavi);
            memset(cellChunk, -1, sizeof cellChunk);
            std::fill(chunkCell, chunkCell + 64, -1);
            int nodes = 0, links = 0, navi = 0;
            for (auto& r : areas) nodes += r.total, links += r.links_;
            for (int a = 0; a < kCount; a++) navi += cellNavi[a].size() / kNavi;
            LOG("Paths: %s, %d nodes, %d links, %d car path nodes; areas of %d from %d (%d bad references)",
                file, nodes, links, navi, kFlaCell * k, kFlaOrigin + kFlaCell * j, bad);
            regionSize = kFlaCell * k; regionOrigin = kFlaOrigin + kFlaCell * j;
            return true;
        }

        template<class T> T& At(int offset, int i) { return *(T*)(thePaths + offset + sizeof(T) * i); }

        void Fill()
        {
            for (int A = 0; A < 64; A++)
            {
                Area& r = areas[A];
                At<void*>(kNodes, A) = r.nodes;
                At<void*>(kLinks, A) = r.links + r.bias;
                At<void*>(kLengths, A) = r.lengths + r.bias;
                At<void*>(kInters, A) = r.inters + r.bias;
                At<void*>(kNaviLinks, A) = r.naviLinks + r.bias;
                At<void*>(kNavis, A) = pool + A * 1024 * kNavi;
                At<int32_t>(kNumNodes, A) = r.total;
                At<int32_t>(kNumVeh, A) = r.veh;
                At<int32_t>(kNumPed, A) = r.total - r.veh;
                At<int32_t>(kNumLinks, A) = r.links_ - r.bias;
                At<int32_t>(kNumNavi, A) = chunkUsed[A];
                memset(thePaths + kDyn1 + 64 * A, 0xff, 64);
                memset(thePaths + kDyn2 + 64 * A, 0xff, 64);
            }
        }

        void Deactivate(int c)
        {
            for (auto& ref : cellRefs[c]) *ref.slot = kEmpty;
            for (int h = 0; h < 2; h++)
                if (int k = cellChunk[c][h]; k >= 0)
                {
                    for (int i = 0; i < 1024; i++) EmptyEntry(pool + ((k << 10) + i) * kNavi);
                    chunkCell[k] = -1; chunkUsed[k] = 0;
                    if (thePaths) At<int32_t>(kNumNavi, k) = 0;
                    cellChunk[c][h] = -1;
                }
        }

        bool Activate(int c)
        {
            int n = cellNavi[c].size() / kNavi, need = (n + 1023) / 1024, got = 0;
            int8_t pick[2] = { -1, -1 };
            for (int k = 0; k < 63 && got < need; k++) if (chunkCell[k] < 0) pick[got++] = k;
            if (got < need) return false;
            for (int h = 0; h < need; h++) cellChunk[c][h] = pick[h], chunkCell[(int)pick[h]] = c;
            for (int i = 0; i < n; i++)
            {
                int k = cellChunk[c][i >> 10], s = i & 1023;
                memcpy(pool + ((k << 10) + s) * kNavi, &cellNavi[c][i * kNavi], kNavi);
                chunkUsed[k] = std::max(chunkUsed[k], s + 1);
            }
            for (int h = 0; h < need; h++) if (thePaths) At<int32_t>(kNumNavi, cellChunk[c][h]) = chunkUsed[(int)cellChunk[c][h]];
            for (auto& ref : cellRefs[c]) *ref.slot = (uint16_t)(cellChunk[c][ref.local >> 10] << 10 | (ref.local & 1023));
            return true;
        }

        void Update(float x, float y)
        {
            int cx = (int)std::floor((x - kFlaOrigin) / kFlaCell), cy = (int)std::floor((y - kFlaOrigin) / kFlaCell);
            if (cx == lastCx && cy == lastCy) return;
            lastCx = cx; lastCy = cy;
            auto dist = [&](int c) { return std::max(std::abs(c % kFlaCells - cx), std::abs(c / kFlaCells - cy)); };
            for (int k = 0; k < 63; k++)
                if (chunkCell[k] >= 0 && dist(chunkCell[k]) > kKeep) Deactivate(chunkCell[k]);
            for (int r = 0; r <= kRadius; r++)
                for (int dy = -r; dy <= r; dy++)
                    for (int dx = -r; dx <= r; dx++)
                    {
                        if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                        int ax = cx + dx, ay = cy + dy, c = ax + ay * kFlaCells;
                        if (ax < 0 || ay < 0 || ax >= kFlaCells || ay >= kFlaCells || cellNavi[c].empty() || cellChunk[c][0] >= 0) continue;
                        while (!Activate(c))
                        {
                            int far = -1;           // make room: the farthest kept area beyond the radius
                            for (int k = 0; k < 63; k++)
                                if (chunkCell[k] >= 0 && dist(chunkCell[k]) > kRadius && (far < 0 || dist(chunkCell[k]) > dist(far))) far = chunkCell[k];
                            if (far < 0) { if (!full) LOG("Paths: car path table full"); full = true; return; }
                            Deactivate(far);
                        }
                    }
        }

        void (*Init_orig)(void*);
        void Init(void* self) { Init_orig(self); thePaths = (uint8_t*)self; Fill(); }
        void (*LoadStream_orig)(void*, void*, int);
        void LoadStream(void* self, void* stream, int area) { if (area >= 64) LoadStream_orig(self, stream, area); }
        void (*LoadArea_orig)(void*, int);
        void LoadArea(void* self, int area) { if (area >= 64) LoadArea_orig(self, area); }
        void (*Unload_orig)(void*, int);
        void Unload(void* self, int area) { if (area >= 64) Unload_orig(self, area); }
        void (*Streaming_orig)(void*, bool);
        void Streaming(void* self, bool force)
        {
            Streaming_orig(self, force);
            if (playerPed && *playerPed) { CVector p = findPlayerCoors(-1); Update(p.x, p.y); }
        }
        void (*Scene_orig)(void*, CVector);
        void Scene(void* self, CVector at) { Scene_orig(self, at); Update(at.x, at.y); }
        void (*RoadBlocks_orig)();
        int32_t* numRoadBlocks;
        void RoadBlocks() { RoadBlocks_orig(); if (numRoadBlocks) *numRoadBlocks = 0; }
    }

    void SetupPaths()
    {
        if (!*pathsSetting) return;
        const char* dir = getenv("ML_PLUGIN_DIR");
        if (!dir) { LOG("Paths: ML_PLUGIN_DIR not set"); return; }
        std::string game = dir;                                 // <game>/modloader/LimitAdjuster
        for (int i = 0; i < 2; i++) game.resize(game.rfind('/'));
        // the fields this code writes, as CPathFind::LoadPathFindData uses them
        size_t n; auto f = Function("_ZN9CPathFind16LoadPathFindDataEP8RwStreami", &n);
        auto has = [&](auto test) { for (size_t i = 0; f && i < n; i++) if (test(f[i])) return true; return false; };
        bool fields = f;
        for (int o : { Paths::kNodes, Paths::kNumNodes, Paths::kNumVeh, Paths::kNumPed, Paths::kNumNavi, Paths::kNumLinks, Paths::kDyn1, Paths::kDyn2 })
            fields = fields && has([o](uint32_t w) { return (w & 0x7fe00000) == 0x52800000 && (int)(w >> 5 & 0xffff) == o; });
        for (int o : { Paths::kNavis, Paths::kLinks, Paths::kLengths, Paths::kInters, Paths::kNaviLinks })
            fields = fields && has([o](uint32_t w) { return (w & 0xffc00000) == 0xf9000000 && (int)((w >> 10 & 0xfff) * 8) == o; });
        if (!fields) { LOG("Paths: CPathFind changed; paths left as they are"); return; }
        Paths::playerPed = (void**)xdl_sym(g_game, "_ZN6CWorld7PlayersE", nullptr);
        Paths::findPlayerCoors = (Paths::CVector (*)(int))xdl_sym(g_game, "_Z15FindPlayerCoorsi", nullptr);
        Paths::numRoadBlocks = (int32_t*)xdl_sym(g_game, "_ZN11CRoadBlocks13NumRoadBlocksE", nullptr);
        if (!Paths::playerPed || !Paths::findPlayerCoors) { LOG("Paths: player lookup not found"); return; }

        // the code first: all of it must be found before the data is read
        std::vector<Patch> code;
        bool ok = true;
        std::vector<std::pair<const char*, PathKind>> pairs;
        for (auto& s : kPathSites)
        {
            if (s.kind == k3000 || s.kind == kM3000 || s.kind == k750) { pairs.push_back({ s.function, s.kind }); continue; }
            size_t n; auto f = Function(s.function, &n);
            uint32_t want = s.kind == kDecode ? 0x1e02f400 : 0x1e18f400;      // scvtf s, w, #3 / fcvtzs w, s, #3
            std::vector<uint32_t*> hits;
            for (size_t i = 0; f && i < n; i++) if ((f[i] & 0xfffffc00) == want) hits.push_back(f + i);
            if (hits.size() != s.count) { LOG("Paths: %s has %zu converts, expected %u", s.function, hits.size(), s.count); ok = false; continue; }
            for (size_t h = 0; h < hits.size(); h++)
                if (s.mask >> h & 1) code.push_back({ hits[h], (*hits[h] & ~(0x3fu << 10)) | 1u << 21 });   // the integer form
        }
        if (!ok) { LOG("Paths: code changed; paths left as they are"); return; }
        if (!Paths::Build((game + "/" + pathsSetting).c_str())) return;
        float size = Paths::regionSize, origin = Paths::regionOrigin;
        for (auto& s : kPathSites)
        {
            if (s.kind == k3000) ok = ok && CollectPair(code, s.function, FloatBits(3000), FloatBits(-origin), s.count);
            if (s.kind == kM3000) ok = ok && CollectPair(code, s.function, FloatBits(-3000), FloatBits(origin), s.count);
            if (s.kind == k750) ok = ok && CollectPair(code, s.function, FloatBits(750), FloatBits(size), s.count);
        }
        if (!ok) { LOG("Paths: code changed; paths left as they are"); return; }
        for (auto& p : code)
            if (!WriteCode(p.p, &p.insn, 1)) { LOG("Paths: cannot write code"); abort(); }
        Hook("_ZN9CPathFind4InitEv", Paths::Init, &Paths::Init_orig);
        Hook("_ZN9CPathFind16LoadPathFindDataEP8RwStreami", Paths::LoadStream, &Paths::LoadStream_orig);
        Hook("_ZN9CPathFind16LoadPathFindDataEi", Paths::LoadArea, &Paths::LoadArea_orig);
        Hook("_ZN9CPathFind18UnLoadPathFindDataEi", Paths::Unload, &Paths::Unload_orig);
        Hook("_ZN9CPathFind15UpdateStreamingEb", Paths::Streaming, &Paths::Streaming_orig);
        Hook("_ZN9CPathFind21LoadSceneForPathNodesE7CVector", Paths::Scene, &Paths::Scene_orig);
        Hook("_ZN11CRoadBlocks4InitEv", Paths::RoadBlocks, &Paths::RoadBlocks_orig);
        LOG("Paths: %zu code sites", code.size());
    }

    // ---- texture streaming (TextureStreamRate, TextureStreamTexels) ----
    // Textures load as small mips first; TextureDatabaseRuntime::UpdateStreaming swaps in the full ones at 512000
    // texels per second of frame time and keeps at most 47M full texels, dropping the oldest above that. HD texture
    // mods need far more of both: walls, fences and the HUD stay blurry or keep reloading. The rate scales the frame
    // time passed in; the cap hides the extra texels from the function's count while it runs.
    float texRate = 8;
    int64_t texSetting = -1;            // millions of texels; -1 auto, 0 the game's own
    uint32_t texExtra = 0;
    uint32_t* storedTexels;
    void (*UpdateTex_orig)(float, bool);
    void UpdateTex(float dt, bool all)
    {
        uint32_t hide = std::min(*storedTexels, texExtra);
        *storedTexels -= hide;
        UpdateTex_orig(dt * texRate, all);
        *storedTexels += hide;
    }

    void SetupTextures()
    {
        constexpr int64_t kVanilla = 0x2d00000;     // the game's cap in UpdateStreaming
        int64_t ram = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE);
        int64_t cap = texSetting < 0 ? std::min<int64_t>(ram / 64, 512 << 20) : texSetting << 20;
        texExtra = (uint32_t)std::max<int64_t>(0, std::min<int64_t>(cap, 2000LL << 20) - kVanilla);
        if (texRate <= 1 && !texExtra) return;
        if (!(storedTexels = (uint32_t*)xdl_sym(g_game, "_ZN22TextureDatabaseRuntime12storedTexelsE", nullptr)))
        {
            LOG("Texture streaming: storedTexels not found, left as it is");
            return;
        }
        texRate = std::max(1.0f, texRate);
        Hook("_ZN22TextureDatabaseRuntime15UpdateStreamingEfb", UpdateTex, &UpdateTex_orig);
        LOG("Texture streaming: rate x%.1f, %lld -> %lld million texels", texRate, (long long)(kVanilla >> 20),
            (long long)((kVanilla + texExtra) >> 20));
    }

    // ---- collision cache (cinfo.bin) ----
    // CColAccel::startCache replays cinfo.bin, the collision and IPL data an earlier start saved, when the file exists
    // and bDontBuildPaths is set. It is only right for the exact map data that wrote it: after map mods are added,
    // changed or removed it overruns its arrays and the game crashes while loading. The cache is keyed here on every
    // file of the modloader folder (name, size, time) and of the game folder's data/: when the key differs, the flag
    // is cleared for that call so the game builds the cache again, and endCache's new file gets the new key.
    char modsDir[512], cacheKeyPath[512];        // plain arrays: no dynamic initializer to run after the constructor
    uint64_t cacheKey;
    bool* cacheFlag;
    void (*startCache_orig)();
    void (*endCache_orig)();

    uint64_t g_hash;
    void HashTree(const std::string& dir, size_t root)
    {
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        std::vector<std::string> names;
        while (dirent* e = readdir(d))
        {
            size_t len = strlen(e->d_name);
            bool log = len > 4 && !strcasecmp(e->d_name + len - 4, ".log");
            if (e->d_name[0] != '.' && !log && strcasecmp(e->d_name, "cinfo.key")) names.push_back(e->d_name);   // skips .data, .profiles
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (auto& n : names)
        {
            std::string path = dir + "/" + n;
            struct stat st;
            if (stat(path.c_str(), &st)) continue;
            if (S_ISDIR(st.st_mode)) { HashTree(path, root); continue; }
            uint64_t parts[2] = { (uint64_t)st.st_size, (uint64_t)st.st_mtime };
            for (char c : path.substr(root)) g_hash = (g_hash ^ (uint8_t)tolower((unsigned char)c)) * 0x100000001b3ull;
            for (size_t i = 0; i < sizeof parts; i++) g_hash = (g_hash ^ ((uint8_t*)parts)[i]) * 0x100000001b3ull;
        }
    }

    void startCache()
    {
        g_hash = 0xcbf29ce484222325ull;
        std::string mods = modsDir;
        HashTree(mods, mods.size());
        auto game = mods.substr(0, mods.rfind('/'));
        HashTree(game + "/data", game.size());
        cacheKey = g_hash ^ (uint64_t)colSlots * 0x9e3779b97f4a7c15ull;     // ColSlots changes the cache's entries
        uint64_t saved = 0;
        if (FILE* f = fopen(cacheKeyPath, "rb")) { if (fread(&saved, sizeof saved, 1, f) != 1) saved = 0; fclose(f); }
        if (saved == cacheKey || !*cacheFlag) return startCache_orig();
        LOG("collision cache: map files changed, building it again");
        *cacheFlag = false;
        startCache_orig();
        *cacheFlag = true;
    }

    void endCache()
    {
        endCache_orig();
        if (FILE* f = fopen(cacheKeyPath, "wb")) { fwrite(&cacheKey, sizeof cacheKey, 1, f); fclose(f); }
    }

    void SetupCache()
    {
        const char* dir = getenv("ML_PLUGIN_DIR");
        cacheFlag = (bool*)xdl_sym(g_game, "bDontBuildPaths", nullptr);
        if (!dir || !cacheFlag) { LOG("collision cache: not checked"); return; }
        snprintf(cacheKeyPath, sizeof cacheKeyPath, "%s/cinfo.key", dir);
        snprintf(modsDir, sizeof modsDir, "%s", dir);
        if (char* slash = strrchr(modsDir, '/')) *slash = 0;    // <game>/modloader
        Hook("_ZN9CColAccel10startCacheEv", startCache, &startCache_orig);
        Hook("_ZN9CColAccel8endCacheEv", endCache, &endCache_orig);
    }

    template<class F> void Hook(const char* name, F* repl, F** orig)
    {
        if (!shadowhook_hook_sym_name(kGame, name, (void*)repl, (void**)orig))
            LOG("%s hook failed: %s", name, shadowhook_to_errmsg(shadowhook_get_errno()));
    }

    // ---- map streaming (PreloadLods, PreloadAnims, UnloadUnusedAfter, FreeMemoryAbove, FreeMemoryInterval, MaxRAM) ----
    // Idea from Proper Streaming (MixMods; Junior_Djjr, Jessica Natalia), written anew from its documented behaviour.
    // LODs are preloaded once per started or loaded game so the far map has no holes; scenery that no entity has used
    // for a while is unloaded (the game only does that when the memory is full); and the least used models are dropped
    // a little at a time before the memory fills up, instead of all at once when it does.
    namespace Streaming
    {
        const int kModels = kModelIdsCeiling, kAnims = 180;    // arrays sized for any ModelIds; modelIds is the count
        int AnimFirst() { return 25575 + modelIds - kModelIdsVanilla + colDelta; }
        const size_t kInfoSize = 20;                // CStreamingInfo: next (int16 index) +0, flags +6, size +0xc, state +0x10
        const size_t kInfoNext = 0, kInfoFlags = 6, kInfoSectors = 0xc, kInfoState = 0x10;
        const int kGameRequired = 2, kMissionRequired = 4, kKeepInMemory = 8, kPriority = 0x10, kLoadingScene = 0x20;
        const size_t kMiRefs = 0x22;                // CBaseModelInfo: uint16 count of entities using the model
        const size_t kEntityModel = 0x32;           // CEntity: int16 model index
        const int kLodLists = 900;                  // CWorld::ms_aLodPtrLists: 30 x 30 CPtrList, nodes { item, next }

        int preloadLods = 1, preloadLodMaxKB = 100, preloadAnims = 0, unusedSec = 60;
        int freePercent = 95, freeIntervalMs = 120, maxRamMB = 0;

        template<class T> T sym(const char* name) { return (T)xdl_sym(g_game, name, nullptr); }
        uint8_t* infos; uint8_t** infoBase; uint8_t** startLoaded; uint8_t** endLoaded;
        void** modelInfos; void*** lodLists; int32_t* memoryUsed; uint32_t* timeMs;
        void* vtAtomic; void* vtTime; void* vtDamage;
        void (*RequestModel)(int, int);
        void (*RemoveModel)(int);
        int32_t* numRequested;
        bool (*RemoveLeastUsed)(unsigned);

        uint8_t* Info(int id) { return infos + (size_t)id * kInfoSize; }
        int64_t MB(int64_t bytes) { return bytes >> 20; }

        // the preload stops at three quarters of the limit, leaving the rest to stream the map around the player
        bool RoomLeft() { return *memoryUsed < *memoryAvailable - *memoryAvailable / 4; }

        // The preload runs alongside the game: a few requests at a time, loaded by the game's own streaming. Loading all
        // of them before the first frame (LoadAllRequested every 64 models) held the loading screen ~12 s, mostly
        // waiting for full-size texture uploads; now the far map fills in over the first seconds of play.
        const int kInFlight = 64;                   // our requests are made while the game has fewer than this pending
        struct Job { const char* what; uint32_t maxSectors; int begin, end, done, skipped; };
        Job jobs[2]; int jobCount, jobAt, queuePos;
        int queue[kModels + kAnims];

        void PreloadStep()
        {
            while (jobAt < jobCount && *numRequested < kInFlight)
            {
                Job& j = jobs[jobAt];
                bool full = queuePos < j.end && !RoomLeft();
                if (queuePos == j.end || full)
                {
                    if (full) LOG("%s preload stopped at three quarters of MemoryAvailable", j.what);
                    LOG("%s preloaded: %d (%d too big), streaming memory %lld of %lld MB", j.what, j.done, j.skipped,
                        (long long)MB(*memoryUsed), (long long)MB(*memoryAvailable));
                    if (++jobAt < jobCount) queuePos = jobs[jobAt].begin;
                    continue;
                }
                int id = queue[queuePos++];
                uint32_t sectors; memcpy(&sectors, Info(id) + kInfoSectors, 4);
                if (!sectors || Info(id)[kInfoState] == 1) continue;
                if (sectors >= j.maxSectors) { j.skipped++; continue; }
                RequestModel(id, kGameRequired);    // game-required: never dropped
                j.done++;
            }
        }

        bool preloaded;
        void PreloadAll()
        {
            static uint8_t seen[kModels];
            int n = 0;
            jobCount = jobAt = 0;
            memset(seen, 0, sizeof seen);
            if (preloadLods)
            {
                for (int l = 0; l < kLodLists; l++)
                    for (auto node = (void**)lodLists[l]; node; node = (void**)node[1])
                    {
                        int16_t id; memcpy(&id, (uint8_t*)node[0] + kEntityModel, 2);
                        if (id >= 0 && id < modelIds && !seen[id]) { seen[id] = 1; queue[n++] = id; }
                    }
                jobs[jobCount++] = { "LODs", (uint32_t)std::max(1, preloadLodMaxKB / 2), 0, n, 0, 0 };   // IMG sectors are 2 KB
            }
            if (preloadAnims)
            {
                int begin = n;
                for (int i = 0; i < kAnims; i++) queue[n++] = AnimFirst() + i;
                jobs[jobCount++] = { "Animations", UINT32_MAX, begin, n, 0, 0 };
            }
            queuePos = jobCount ? jobs[0].begin : 0;
            LOG("Preload of %d models started", n);
        }

        // shortcut: the timer counts from when the last entity let go, not by distance to the drawing range as the PC
        // mod does; add a distance test if models near the edge reload too often.
        uint32_t unusedSince[kModels];
        bool IsScenery(int id)
        {
            void* mi = modelInfos[id];
            if (!mi) return false;
            void* vt = *(void**)mi;
            return vt == vtAtomic || vt == vtTime || vt == vtDamage;
        }

        void UnloadUnused(uint32_t now)
        {
            const uint8_t keep = kGameRequired | kMissionRequired | kKeepInMemory | kPriority | kLoadingScene;
            uint8_t* end = *endLoaded;
            for (uint8_t* p = *startLoaded; p && p != end;)
            {
                int16_t next; memcpy(&next, p + kInfoNext, 2);
                uint8_t* following = next < 0 ? nullptr : *infoBase + (size_t)next * kInfoSize;
                int id = (int)((p - infos) / (ptrdiff_t)kInfoSize);
                if (id >= 0 && id < modelIds && p != *startLoaded && IsScenery(id) && !(p[kInfoFlags] & keep))
                {
                    uint16_t refs; memcpy(&refs, (uint8_t*)modelInfos[id] + kMiRefs, 2);
                    if (refs) unusedSince[id] = 0;
                    else if (!unusedSince[id]) unusedSince[id] = now ? now : 1;
                    else if (now - unusedSince[id] >= (uint32_t)unusedSec * 1000) { RemoveModel(id); unusedSince[id] = 0; }
                }
                p = following;
            }
        }

        int64_t RssMB()
        {
            long pages = 0, rss = 0;
            if (FILE* f = fopen("/proc/self/statm", "r")) { if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = 0; fclose(f); }
            return MB((int64_t)rss * sysconf(_SC_PAGESIZE));
        }

        void (*Process_orig)();
        uint32_t lastUnused, lastFree, lastRss;
        int64_t rssMB;
        void Process()
        {
            Process_orig();
            uint32_t now = *timeMs;
            if (!preloaded && now > 0) { preloaded = true; PreloadAll(); lastUnused = lastFree = lastRss = now; }
            PreloadStep();
            if (now < lastUnused) lastUnused = lastFree = lastRss = now;     // a new game reset the clock
            if (unusedSec && now - lastUnused >= 1000) { lastUnused = now; UnloadUnused(now); }
            if (maxRamMB && now - lastRss >= 1000) { lastRss = now; rssMB = RssMB(); }
            int64_t used = *memoryUsed, avail = *memoryAvailable;
            bool ram = maxRamMB && rssMB > maxRamMB;
            if ((freePercent && used * 100 > avail * freePercent) || ram)
            {
                uint32_t interval = (uint32_t)freeIntervalMs;
                if (used * 100 > avail * 98 || ram) interval /= 2;           // close to the limit: twice as fast
                if (now - lastFree >= interval) { lastFree = now; RemoveLeastUsed(kLoadingScene); }
            }
        }

        // a started or loaded game preloads again
        void (*Init3_orig)(const char*);
        void Init3(const char* dat) { Init3_orig(dat); preloaded = false; jobCount = 0; }
        void (*Restart_orig)();
        void Restart() { Restart_orig(); preloaded = false; jobCount = 0; }

        void Setup()
        {
            if (!preloadLods && !preloadAnims && !unusedSec && !freePercent && !maxRamMB) return;
            if (unusedSec && unusedSec < 30) unusedSec = 30;
            infos = sym<uint8_t*>("_ZN10CStreaming16ms_aInfoForModelE");
            infoBase = sym<uint8_t**>("_ZN14CStreamingInfo13ms_pArrayBaseE");
            startLoaded = sym<uint8_t**>("_ZN10CStreaming19ms_pStartLoadedListE");
            endLoaded = sym<uint8_t**>("_ZN10CStreaming17ms_pEndLoadedListE");
            modelInfos = sym<void**>("_ZN10CModelInfo16ms_modelInfoPtrsE");
            lodLists = sym<void***>("_ZN6CWorld15ms_aLodPtrListsE");
            memoryUsed = sym<int32_t*>("_ZN10CStreaming13ms_memoryUsedE");
            timeMs = sym<uint32_t*>("_ZN6CTimer22m_snTimeInMillisecondsE");
            auto vt = [](const char* name) -> void* { auto p = sym<uint8_t*>(name); return p ? p + 16 : nullptr; };
            vtAtomic = vt("_ZTV16CAtomicModelInfo"); vtTime = vt("_ZTV14CTimeModelInfo"); vtDamage = vt("_ZTV22CDamageAtomicModelInfo");
            RequestModel = sym<void(*)(int, int)>("_ZN10CStreaming12RequestModelEii");
            RemoveModel = sym<void(*)(int)>("_ZN10CStreaming11RemoveModelEi");
            numRequested = sym<int32_t*>("_ZN10CStreaming21ms_numModelsRequestedE");
            RemoveLeastUsed = sym<bool(*)(unsigned)>("_ZN10CStreaming20RemoveLeastUsedModelEj");
            if (!(infos && infoBase && startLoaded && endLoaded && modelInfos && lodLists && memoryUsed && memoryAvailable
                  && timeMs && vtAtomic && vtTime && vtDamage && RequestModel && RemoveModel && numRequested && RemoveLeastUsed))
            {
                LOG("Map streaming: a game symbol is missing, left as it is");
                return;
            }
            Hook("_ZN5CGame7ProcessEv", Process, &Process_orig);
            Hook("_ZN5CGame5Init3EPKc", Init3, &Init3_orig);
            Hook("_ZN5CGame24InitialiseWhenRestartingEv", Restart, &Restart_orig);
            LOG("Map streaming: LODs %d (under %d KB), anims %d, unload unused after %d s, free memory above %d%%",
                preloadLods, preloadLodMaxKB, preloadAnims, unusedSec, freePercent);
        }
    }

    // ---- ini (<plugin folder>/III.VC.SA.LimitAdjuster.ini, written with the defaults when missing) ----
    const char* kIniName = "III.VC.SA.LimitAdjuster.ini";
    const char* kDefaultIni =
        "; Open Limit Adjuster for GTA San Andreas Android 2.11\n"
        ";\n"
        "; Every pool here is unlimited by default: it gets room for its ceiling when the game creates it, and only the\n"
        "; slots that are used cost memory.\n"
        ";   Key = unlimited   the ceiling (the default)\n"
        ";   Key = 5000        that many, up to the ceiling\n"
        ";   Key = 0           the game's own limit, not touched\n"
        "; Changes apply at the next game start. Saves made with larger Objects keep needing them.\n"
        "[SALIMITS]\n"
        "; Map: entries in the world's sector lists, entity links, buildings and dummies (32767 at most), objects,\n"
        "; collision models. These are what map and object mods run out of.\n"
        "PtrNodeSingle = unlimited\n"
        "PtrNodeDouble = unlimited\n"
        "EntryInfoNode = unlimited\n"
        "Buildings = unlimited\n"
        "Objects = unlimited\n"
        "Dummys = unlimited\n"
        "ColModel = unlimited\n"
        "; Peds and vehicles that can exist at once. The game doesn't spawn more by itself; scripts and mods can create\n"
        "; more. Peds and PedIntelligence are one count (the smaller applies, 0 on either keeps both).\n"
        "Peds = unlimited\n"
        "PedIntelligence = unlimited\n"
        "Vehicles = unlimited\n"
        "; AI: tasks, events and routes of peds\n"
        "Task = unlimited\n"
        "Event = unlimited\n"
        "PointRoute = unlimited\n"
        "PatrolRoute = unlimited\n"
        "NodeRoute = unlimited\n"
        "TaskAllocator = unlimited\n"
        "PedAttractors = unlimited\n"
        "; Vehicle models loaded at once (their parts and lights); the game crashes past it with many car mods\n"
        "VehicleStructs = unlimited\n"
        "; Collision quad tree, car reflection data per material and model\n"
        "QuadTreeNodes = unlimited\n"
        "EnvMapMaterials = unlimited\n"
        "EnvMapAtomics = unlimited\n"
        "SpecMapMaterials = unlimited\n"
        "; Streaming memory for models in MB: auto (a sixteenth of the RAM, up to 512), a number, a share of the RAM\n"
        "; (25%), or 0 for the game's own 50. When it is full, the game drops models and loads them again (pop-in).\n"
        "MemoryAvailable = auto\n"
        "; Entities with their model loaded at once; the game's 1500 runs out with map mods, and turning the camera then\n"
        "; stutters as models are deleted and made again\n"
        "RwObjectInstances = unlimited\n"
        "; Entities the renderer lists every frame; a long draw distance runs these out first\n"
        "VisibleEntityPtrs = unlimited\n"
        "VisibleLodPtrs = unlimited\n"
        "InvisibleEntityPtrs = unlimited\n"
        "VisibleSuperLodPtrs = unlimited\n"
        "; IDE definitions of each kind (objs, objs with damage, LODs, tobj, weap, hier/anim, cars, peds). Still limited\n"
        "; by the game's 20000 model ids. New car and ped ids need more than this (handling, colours, audio).\n"
        "AtomicModels = unlimited\n"
        "DamageAtomicModels = unlimited\n"
        "LodAtomicModels = unlimited\n"
        "TimeModels = unlimited\n"
        "LodTimeModels = unlimited\n"
        "WeaponModels = unlimited\n"
        "ClumpModels = unlimited\n"
        "VehicleModels = unlimited\n"
        "PedModels = unlimited\n"
        "; Model ids (IDE ids, 0 .. this - 1). The game's 20000 when 0; up to 26432 (unlimited), in steps of 32. Raising it moves the\n"
        "; TXD and later streaming ids up by as much, for this game only: saves and other mods keep working, but a mod\n"
        "; that assumes model ids end at 20000 won't see the new ones.\n"
        "ModelIds = 0\n"
        "; Collision slots (COL files; the stock map uses 252 of the game's 255). Up to 4095, in steps of 32: their\n"
        "; streaming ids come out of ModelIds' room (each slot past 255 is one model id fewer). Off when 0.\n"
        "ColSlots = 0\n"
        "; World size in units (the game's 6000, +-3000, when 0): 12800, 25600 or 51200 (unlimited). For maps past\n"
        "; the original one; costs N x N x 16 bytes for the sectors (16 MB at 51200). Paths, water, radar and zones\n"
        "; keep the old area.\n"
        "WorldSize = 0\n"
        "; Path nodes in fastman92's FLA4 format (for example Project Eagle's paths.img), relative to the game folder;\n"
        "; replaces the game's paths, for maps past the original. Off when empty.\n"
        "Paths =\n"
        "; IPL files with instances (gta.dat's and those map mods add); the game holds 40. Up to 4096.\n"
        "EntityIpl = unlimited\n"
        "; IMG archives (gta.dat's IMG lines and those Mod Loader adds); the game holds 8. Up to 127, each under 2 GB.\n"
        "ImgArchives = unlimited\n"
        "; Full-size textures: how fast they replace the small ones that load first (times the game's 512000 texels a\n"
        "; second) and how many millions of texels stay loaded (auto: RAM / 64 bytes, up to 512; 0 = the game's 45).\n"
        "; HD texture mods need both raised, or walls and the HUD stay blurry and keep reloading.\n"
        "TextureStreamRate = 8\n"
        "TextureStreamTexels = auto\n"
        "; Map streaming. LODs (low detail models seen from far away) are loaded when a game starts or loads, so the far\n"
        "; map has no holes; LODs this size (KB) or bigger are left to the game. 0 = off.\n"
        "PreloadLods = 1\n"
        "PreloadLodMaxKB = 100\n"
        "PreloadAnims = 0\n"
        "; Scenery no entity has used for this many seconds is unloaded (min 30, 0 = off; the game waits until memory is full).\n"
        "UnloadUnusedAfter = 60\n"
        "; Above this share of MemoryAvailable (or of MaxRAM, in MB, 0 = off), one least used model is unloaded every\n"
        "; FreeMemoryInterval ms (twice as often above 98%), so the limit is not hit all at once. 0 = off.\n"
        "FreeMemoryAbove = 95\n"
        "FreeMemoryInterval = 120\n"
        "MaxRAM = 0\n";

    void LoadConfig()
    {
        const char* dir = getenv("ML_PLUGIN_DIR");
        if (!dir) { LOG("ML_PLUGIN_DIR not set; using the defaults"); return; }
        std::string path = std::string(dir) + "/" + kIniName;
        FILE* f = fopen(path.c_str(), "r");
        if (!f)
        {
            if ((f = fopen(path.c_str(), "w"))) { fputs(kDefaultIni, f); fclose(f); }
            return;
        }
        char line[512];
        while (fgets(line, sizeof line, f))
        {
            char key[64], val[64];
            if (sscanf(line, " %63[^=; \t] = %63[^; \t\r\n]", key, val) != 2) continue;
            if (!strcasecmp(key, "MemoryAvailable"))
            {
                int64_t ram = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE);
                memorySetting = !strcasecmp(val, "auto") ? -1
                              : strchr(val, '%') ? ram / 100 * std::max(0, std::min(100, atoi(val)))
                              : (int64_t)std::max(0, atoi(val)) << 20;
            }
            struct { const char* name; int* value; } ints[] = {
                { "PreloadLods", &Streaming::preloadLods }, { "PreloadLodMaxKB", &Streaming::preloadLodMaxKB },
                { "PreloadAnims", &Streaming::preloadAnims }, { "UnloadUnusedAfter", &Streaming::unusedSec },
                { "FreeMemoryAbove", &Streaming::freePercent }, { "FreeMemoryInterval", &Streaming::freeIntervalMs },
                { "MaxRAM", &Streaming::maxRamMB } };
            for (auto& k : ints)
                if (!strcasecmp(key, k.name)) *k.value = std::max(0, atoi(val));
            if (!strcasecmp(key, "TextureStreamRate")) texRate = atof(val);
            if (!strcasecmp(key, "TextureStreamTexels")) texSetting = !strcasecmp(val, "auto") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "RwObjectInstances"))
                rwObjectsSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "EntityIpl"))
                iplSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "Paths")) snprintf(pathsSetting, sizeof pathsSetting, "%s", val);
            if (!strcasecmp(key, "WorldSize"))
                worldSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "ColSlots"))
                colSlotsSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "ModelIds"))
                modelIdsSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            if (!strcasecmp(key, "ImgArchives"))
                imgSetting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            for (auto& def : stores)
                if (!strcasecmp(key, def.key))
                    def.setting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            for (auto& def : arrays)
                if (!strcasecmp(key, def.key))
                    def.setting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
            for (auto& def : pools)
                if (!strcasecmp(key, def.key))
                    def.setting = !strcasecmp(val, "unlimited") ? -1 : std::max(0, atoi(val));
        }
        fclose(f);
    }
}

__attribute__((constructor)) static void OpenLAInit()
{
    if (!(g_game = xdl_open(kGame, XDL_DEFAULT))) { LOG("%s not loaded", kGame); return; }
    if (!BuildIdMatches()) { LOG("not GTA San Andreas 2.11 arm64; nothing changed"); return; }
    LoadConfig();
    // before any hook, and before anything looks up the model tables, which may move
    bool relocations = ReadRelocations();
    if (relocations) { SetupModelIds(); SetupWorld(); }
    SetupPaths();
    Hook(kPools, Pools, &Pools_orig);
    if (colSlots > kColSlotsVanilla) Hook("_ZN9CColStore10InitialiseEv", ColInit, &ColInit_orig);
    if ((GetFirstAtomic = (void* (*)(void*))xdl_sym(g_game, "_Z14GetFirstAtomicP7RpClump", nullptr)))
        Hook("_Z8sortLODsPKvS0_", SortLods, &sortLODs_orig);
    iplPool = (CPool**)xdl_sym(g_game, "_ZN9CIplStore8ms_pPoolE", nullptr);
    buildingPool = (CPool**)xdl_sym(g_game, "_ZN6CPools16ms_pBuildingPoolE", nullptr);
    dummyPool = (CPool**)xdl_sym(g_game, "_ZN6CPools13ms_pDummyPoolE", nullptr);
    objectPool = (CPool**)xdl_sym(g_game, "_ZN6CPools14ms_pObjectPoolE", nullptr);
    WorldAdd = (void (*)(void*))xdl_sym(g_game, "_ZN6CWorld3AddEP7CEntity", nullptr);
    WorldRemove = (void (*)(void*))xdl_sym(g_game, "_ZN6CWorld6RemoveEP7CEntity", nullptr);
    RemoveCarGenerators = (void (*)(uint8_t))xdl_sym(g_game, "_ZN17CTheCarGenerators19RemoveCarGeneratorsEh", nullptr);
    if (iplPool && buildingPool && dummyPool && objectPool && WorldAdd && WorldRemove && RemoveCarGenerators)
        Hook("_ZN9CIplStore9RemoveIplEi", RemoveIpl, &RemoveIpl_orig);
    else
        LOG("Buildings, Dummys: CIplStore::RemoveIpl's symbols not found; keep them at 32767");
    Hook("_ZN6CPools9GetPedRefEP4CPed", PedRef, &PedRef_orig);
    Hook("_ZN6CPools13GetVehicleRefEP8CVehicle", VehicleRef, &VehicleRef_orig);
    Hook("_ZN6CPools12GetObjectRefEP7CObject", ObjectRef, &ObjectRef_orig);
    Hook(kQuadTree, QuadTree, &QuadTree_orig);
    Hook(kVehicles, Vehicles, &Vehicles_orig);
    Hook(kEnvMap, EnvMap, &EnvMap_orig);
    memoryAvailable = (int32_t*)xdl_sym(g_game, "_ZN10CStreaming18ms_memoryAvailableE", nullptr);
    rwObjects = (LinkList*)xdl_sym(g_game, "_ZN10CStreaming20ms_rwObjectInstancesE", nullptr);
    Hook("_ZN10CStreaming5Init2Ev", Init2, &Init2_orig);
    LOG("hooks installed");
    SetupStores();
    SetupIpl();
    SetupCache();
    SetupTextures();
    Streaming::Setup();
    if (relocations)
    {
        for (auto& def : arrays) Move(def);
        SetupImgs();
    }
    else
        LOG("no relocation table; model ids, render lists and IMG archives left as they are");
}
