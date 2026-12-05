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
        uint32_t elemSize;
        uint32_t vanilla;       // the 2.11 count
        uint32_t ceiling;       // what unlimited gives
        int32_t setting = -1;   // from the ini: -1 unlimited, 0 the game's own, else a count
    };

    // Building and dummy indices are 16-bit in the game's IPL records, hence 32767.
    // Peds, ped intelligence and vehicles are not here: the PC version keeps replays from reading their larger indices,
    // which is not ported.
    PoolDef pools[] =
    {
        { "PtrNodeSingle", "_ZN6CPools25ms_pPtrNodeSingleLinkPoolE", 16,  75000, 1000000 },
        { "PtrNodeDouble", "_ZN6CPools25ms_pPtrNodeDoubleLinkPoolE", 24,  6000,  200000 },
        { "EntryInfoNode", "_ZN6CPools21ms_pEntryInfoNodePoolE",     40,  500,   200000 },
        { "Buildings",     "_ZN6CPools16ms_pBuildingPoolE",          96,  14000, 32767 },
        { "Objects",       "_ZN6CPools14ms_pObjectPoolE",            544, 350,   20000 },
        { "Dummys",        "_ZN6CPools13ms_pDummyPoolE",             96,  3500,  32767 },
        { "ColModel",      "_ZN6CPools16ms_pColModelPoolE",          56,  10150, 100000 },
        { "Task",          "_ZN6CPools12ms_pTaskPoolE",              168, 500,   50000 },
        { "Event",         "_ZN6CPools13ms_pEventPoolE",             88,  200,   20000 },
        { "PointRoute",    "_ZN6CPools18ms_pPointRoutePoolE",        100, 64,    4096 },
        { "PatrolRoute",   "_ZN6CPools19ms_pPatrolRoutePoolE",       420, 32,    4096 },
        { "NodeRoute",     "_ZN6CPools17ms_pNodeRoutePoolE",         36,  64,    4096 },
        { "TaskAllocator", "_ZN6CPools21ms_pTaskAllocatorPoolE",     48,  16,    4096 },
        { "PedAttractors", "_ZN6CPools20ms_pPedAttractorPoolE",      236, 64,    4096 },
    };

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
        if (pool->size != (int32_t)def.vanilla || pool->firstFree != -1 || !pool->ownsAllocations)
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

    void (*Initialise_orig)();
    void Initialise()
    {
        Initialise_orig();
        for (auto& def : pools) Resize(def);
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
        "; AI: tasks, events and routes of peds\n"
        "Task = unlimited\n"
        "Event = unlimited\n"
        "PointRoute = unlimited\n"
        "PatrolRoute = unlimited\n"
        "NodeRoute = unlimited\n"
        "TaskAllocator = unlimited\n"
        "PedAttractors = unlimited\n";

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
    if (shadowhook_hook_sym_name(kGame, "_ZN6CPools10InitialiseEv", (void*)Initialise, (void**)&Initialise_orig))
        LOG("pools hooked");
    else
        LOG("CPools::Initialise hook failed: %s", shadowhook_to_errmsg(shadowhook_get_errno()));
}
