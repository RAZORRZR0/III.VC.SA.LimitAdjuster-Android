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
#include <string>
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

    int32_t* memoryAvailable;
    void (*Init2_orig)();
    void Init2()
    {
        Init2_orig();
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

    void Move(ArrayDef& def)
    {
        if (def.setting == 0) return;
        size_t symSize = 0;
        auto old = (uint8_t*)xdl_sym(g_game, def.symbol, &symSize);
        uint32_t want = def.setting < 0 ? def.ceiling : std::min<uint32_t>(def.setting, def.ceiling);
        if (!old || symSize != (size_t)def.vanilla * def.elemSize)
        {
            LOG("%s: not the expected array, left as it is", def.key);
            return;
        }
        if (want <= def.vanilla) return;
        auto copy = (uint8_t*)calloc(want, def.elemSize);
        if (!copy) return;
        memcpy(copy, old, symSize);
        int moved = 0;
        for (size_t i = 0; i < g_relaCount; i++)
        {
            auto slot = (void**)(g_base + g_rela[i].r_offset);
            if (*slot == old && WritePointer(slot, copy)) moved++;
        }
        if (!moved) { free(copy); LOG("%s: no reference found, left as it is", def.key); return; }
        LOG("%s: %u -> %u (%d references)", def.key, def.vanilla, want, moved);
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

    template<class F> void Hook(const char* name, F* repl, F** orig)
    {
        if (!shadowhook_hook_sym_name(kGame, name, (void*)repl, (void**)orig))
            LOG("%s hook failed: %s", name, shadowhook_to_errmsg(shadowhook_get_errno()));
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
        "PedModels = unlimited\n";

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
    Hook("_ZN10CStreaming5Init2Ev", Init2, &Init2_orig);
    LOG("hooks installed");
    SetupStores();
    if (ReadRelocations())
        for (auto& def : arrays) Move(def);
    else
        LOG("no relocation table; render lists left as they are");
}
