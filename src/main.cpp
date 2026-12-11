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

    // Building and dummy indices are 16-bit in the game's IPL records, hence 32767. 2.11 has no replays, so peds and
    // vehicles need no replay guard as on PC. Peds and PedIntelligence always have the same size.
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
        { "Buildings",        "_ZN6CPools16ms_pBuildingPoolE",          kPools, 96,  14000, 32767 },
        { "Objects",          "_ZN6CPools14ms_pObjectPoolE",            kPools, 544, 350,   20000 },
        { "Dummys",           "_ZN6CPools13ms_pDummyPoolE",             kPools, 96,  3500,  32767 },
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

    // returns the new array, or null when the array stays where it is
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
        for (size_t i = 0; i < g_relaCount; i++)
        {
            auto slot = (void**)(g_base + g_rela[i].r_offset);
            if (*slot == old && WritePointer(slot, copy)) moved++;
        }
        if (!moved) { free(copy); LOG("%s: no reference found, left as it is", def.key); return nullptr; }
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
    constexpr int kModelIds = 20000;     // CModelInfo::ms_modelInfoPtrs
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
        if (id < 0 || id >= kModelIds || def.extraCount >= def.extraSize)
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
        cacheKey = g_hash;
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
        const int kModels = 20000, kAnimFirst = 25575, kAnims = 180;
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
        void (*LoadAllRequested)(bool);
        bool (*RemoveLeastUsed)(unsigned);

        uint8_t* Info(int id) { return infos + (size_t)id * kInfoSize; }
        int64_t MB(int64_t bytes) { return bytes >> 20; }

        // the preload stops at three quarters of the limit, leaving the rest to stream the map around the player
        bool RoomLeft() { return *memoryUsed < *memoryAvailable - *memoryAvailable / 4; }

        void Preload(const int* ids, int count, const char* what, uint32_t maxSectors)
        {
            int done = 0, skipped = 0, batch = 0;
            for (int i = 0; i < count; i++)
            {
                int id = ids[i];
                uint32_t sectors; memcpy(&sectors, Info(id) + kInfoSectors, 4);
                if (!sectors || Info(id)[kInfoState] == 1) continue;
                if (sectors >= maxSectors) { skipped++; continue; }
                if (!RoomLeft()) { LOG("%s preload stopped at three quarters of MemoryAvailable", what); break; }
                RequestModel(id, kGameRequired);    // game-required: never dropped
                done++;
                if (++batch == 64) { LoadAllRequested(false); batch = 0; }
            }
            if (batch) LoadAllRequested(false);
            LOG("%s preloaded: %d (%d too big), streaming memory %lld of %lld MB", what, done, skipped,
                (long long)MB(*memoryUsed), (long long)MB(*memoryAvailable));
        }

        bool preloaded;
        void PreloadAll()
        {
            static int ids[kModels];
            static uint8_t seen[kModels];
            int n = 0;
            memset(seen, 0, sizeof seen);
            for (int l = 0; l < kLodLists; l++)
                for (auto node = (void**)lodLists[l]; node; node = (void**)node[1])
                {
                    int16_t id; memcpy(&id, (uint8_t*)node[0] + kEntityModel, 2);
                    if (id >= 0 && id < kModels && !seen[id]) { seen[id] = 1; ids[n++] = id; }
                }
            if (preloadLods) Preload(ids, n, "LODs", (uint32_t)std::max(1, preloadLodMaxKB / 2));   // IMG sectors are 2 KB
            if (preloadAnims)
            {
                for (int i = 0; i < kAnims; i++) ids[i] = kAnimFirst + i;
                Preload(ids, kAnims, "Animations", UINT32_MAX);
            }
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
                if (id >= 0 && id < kModels && p != *startLoaded && IsScenery(id) && !(p[kInfoFlags] & keep))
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
        void Init3(const char* dat) { Init3_orig(dat); preloaded = false; }
        void (*Restart_orig)();
        void Restart() { Restart_orig(); preloaded = false; }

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
            LoadAllRequested = sym<void(*)(bool)>("_ZN10CStreaming22LoadAllRequestedModelsEb");
            RemoveLeastUsed = sym<bool(*)(unsigned)>("_ZN10CStreaming20RemoveLeastUsedModelEj");
            if (!(infos && infoBase && startLoaded && endLoaded && modelInfos && lodLists && memoryUsed && memoryAvailable
                  && timeMs && vtAtomic && vtTime && vtDamage && RequestModel && RemoveModel && LoadAllRequested && RemoveLeastUsed))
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
    Hook(kPools, Pools, &Pools_orig);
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
    if (ReadRelocations())
    {
        for (auto& def : arrays) Move(def);
        SetupImgs();
    }
    else
        LOG("no relocation table; render lists and IMG archives left as they are");
}
