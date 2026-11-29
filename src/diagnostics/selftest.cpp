// n1ssan-dll / src/diagnostics/selftest.cpp
//
// The pass is deliberately made of the operations the runtime performs on every
// apply - Create, attribute write, cache read-back, Remove - so a green run
// means the parts a bare "injected" line says nothing about are working.

#include "diagnostics/selftest.h"

#include "diagnostics/log.h"
#include "inventory/armory_inventory.h"
#include "inventory/attachments.h"
#include "inventory/loot_socache.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    std::string g_requestPath;
    std::string g_resultPath;
    uint64_t g_lastCheckMs = 0;

    // The steps, so the result file can say how many of how many passed.
    struct Result
    {
        std::vector<std::string> lines;
        int passed = 0;
        int failed = 0;

        void Add(bool ok, const char* step, const std::string& detail)
        {
            char line[320]{};
            std::snprintf(line, sizeof(line), "%s %s: %s", ok ? "PASS" : "FAIL", step,
                detail.c_str());

            lines.push_back(line);

            if (ok)
                ++passed;
            else
                ++failed;

            Log("[selftest] %s", line);
        }
    };

    void Run(Result& result);

    bool FileExists(const std::string& path)
    {
        return !path.empty() &&
            GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    }

    // SEH and unwinding objects cannot share a function (C2712), so the guard
    // is its own frame holding nothing but a reference. True = the pass ran to
    // the end without faulting.
    bool RunGuarded(Result& result)
    {
        __try
        {
            Run(result);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // A projected instance's id: the same function the runtime uses, so the id
    // the test creates is the id the next projection would give the same item.
    uint64_t MakeId(const char* instance, uint16_t definition, int paintKit)
    {
        const uint64_t createdAt = static_cast<uint64_t>(std::time(nullptr)) * 1000ull;

        return ArmoryInventory::ProjectedItemId(
            instance, definition, 4, 3, paintKit, 42, 0.25f, -1, createdAt);
    }

    bool CreateSkin(Result& result, uint64_t& id)
    {
        const uint16_t definition = 7;   // an AK-47: a paint kit the schema knows
        id = MakeId("selftest-skin", definition, 180);

        LootSOCache::NewItem request{};
        request.id = id;
        request.definition = definition;
        request.quality = 4;
        request.rarity = 3;
        request.paintKit = 180;
        request.seed = 42;
        request.wear = 0.25f;
        request.statTrak = -1;
        request.pickup = 0;

        const LootSOCache::CreateResult created = LootSOCache::Create(request);
        const bool ok = created == LootSOCache::CreateResult::Ok ||
            created == LootSOCache::CreateResult::AlreadyExists;

        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "def=%u paint=180 id=%016llX (%d)",
            definition, static_cast<unsigned long long>(id), static_cast<int>(created));
        result.Add(ok, "create-skin", detail);
        return ok;
    }

    void ReadBack(Result& result, uint64_t id)
    {
        uint16_t definition = 0;
        const bool ok = LootSOCache::ReadDefinition(id, definition) && definition == 7;

        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "definition=%u (expected 7)", definition);
        result.Add(ok, "read-back", detail);
    }

    bool CreateSticker(Result& result, uint64_t& id)
    {
        const uint16_t definition = 1209;   // "Sticker"
        const int kit = 4565;

        id = MakeId("selftest-sticker", definition, 0);

        LootSOCache::NewItem request{};
        request.id = id;
        request.definition = definition;
        request.quality = 4;
        request.rarity = 3;
        request.statTrak = -1;
        request.stickerKit = kit;
        request.pickup = 0;

        const LootSOCache::CreateResult created = LootSOCache::Create(request);
        const bool ok = created == LootSOCache::CreateResult::Ok ||
            created == LootSOCache::CreateResult::AlreadyExists;

        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "def=%u kit=%d id=%016llX (%d)",
            definition, kit, static_cast<unsigned long long>(id), static_cast<int>(created));
        result.Add(ok, "create-sticker", detail);
        return ok;
    }

    void StickerIdentity(Result& result, uint64_t id)
    {
        void* item = LootSOCache::Find(id);
        Attachments::Set set;

        const bool ok = item && Attachments::Read(item, set) &&
            set.stickers[0].kit == 4565;

        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "kit=%d (expected 4565)", set.stickers[0].kit);
        result.Add(ok, "sticker-identity", detail);
    }

    void StorageUnit(Result& result, uint64_t& id)
    {
        const uint16_t definition = 1201;   // a Storage Unit

        id = MakeId("selftest-unit", definition, 0);

        LootSOCache::NewItem request{};
        request.id = id;
        request.definition = definition;
        request.quality = 4;
        request.rarity = 3;
        request.statTrak = -1;
        request.pickup = 0;
        request.customName = "selftest";

        const LootSOCache::CreateResult created = LootSOCache::Create(request);
        const bool made = created == LootSOCache::CreateResult::Ok ||
            created == LootSOCache::CreateResult::AlreadyExists;

        result.Add(made, "create-unit", made ? "the unit is in the cache" : "could not be made");

        if (!made)
            return;

        // "items count" and a label date: the two writes a unit needs before CS2
        // draws its count. This is the path a put-in/take-out lands on.
        const bool written = LootSOCache::SetCasketInfo(id, 1,
            static_cast<uint32_t>(std::time(nullptr)));
        result.Add(written, "unit-info", written ? "items count and date written"
                                                 : "could not be written");
    }

    void Cleanup(Result& result, const uint64_t* ids, int count)
    {
        int removed = 0;

        for (int i = 0; i < count; ++i)
        {
            if (ids[i] && LootSOCache::Remove(ids[i], false))
                ++removed;
        }

        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "%d of %d removed", removed, count);
        result.Add(removed == count, "cleanup", detail);
    }

    void Run(Result& result)
    {
        if (!LootSOCache::InventoryReady())
        {
            result.Add(false, "inventory", "the shared object cache has no item type cache");
            return;
        }

        uint64_t skin = 0;
        uint64_t sticker = 0;
        uint64_t unit = 0;

        if (CreateSkin(result, skin))
            ReadBack(result, skin);

        if (CreateSticker(result, sticker))
            StickerIdentity(result, sticker);

        StorageUnit(result, unit);

        const uint64_t ids[] = { skin, sticker, unit };
        Cleanup(result, ids, 3);
    }

    void WriteResult(const Result& result)
    {
        std::ofstream file(g_resultPath, std::ios::binary | std::ios::trunc);
        if (!file)
        {
            Log("[selftest] the result file could not be written");
            return;
        }

        file << "# n1ssan self-test " << BuildId() << "\n";

        for (const std::string& line : result.lines)
            file << line << "\n";

        file << (result.failed == 0 ? "RESULT PASS " : "RESULT FAIL ")
             << result.passed << "/" << (result.passed + result.failed) << "\n";
    }
}

namespace SelfTest
{
    void Initialize(const std::string& statusDirectory)
    {
        g_requestPath.clear();
        g_resultPath.clear();

        if (statusDirectory.empty())
            return;

        g_requestPath = statusDirectory + "\\selftest.request";
        g_resultPath = statusDirectory + "\\selftest.result";
    }

    void Tick()
    {
        if (g_requestPath.empty())
            return;

        const uint64_t now = NowMs();

        if (g_lastCheckMs != 0 && now - g_lastCheckMs < 1000)
            return;

        g_lastCheckMs = now;

        if (!FileExists(g_requestPath))
            return;

        // Taken before anything runs: a pass that dies half way must not be
        // repeated by the next session, which would crash it too.
        DeleteFileA(g_requestPath.c_str());

        Log("[selftest] requested: running the inventory self-test");

        Result result;

        if (!RunGuarded(result))
            result.Add(false, "pass", "an exception stopped the test");

        WriteResult(result);

        Log("[selftest] %s %d/%d - %s", result.failed == 0 ? "PASS" : "FAIL",
            result.passed, result.passed + result.failed, g_resultPath.c_str());

        LogStatus(result.failed == 0 ? "READY" : "DEGRADED",
            result.failed == 0 ? "selftest_passed" : "selftest_failed", "E_NONE");
    }
}
