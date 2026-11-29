// n1ssan-dll / src/inventory/containers.cpp
// Parses <bridge>/armory-containers.txt - the drop table of every container the
// Armory can put in the inventory - and rolls one opening from it.
//
// The file is line oriented on purpose (see the Bridge's containers.ts):
//
//   c <definition> <souvenir 0|1> <pool count> <rare count> <name>
//   p <definition> <paintKit> <tier> <minFloat> <maxFloat> <statTrak 0|1>
//   r <definition> <paintKit> <tier> <minFloat> <maxFloat> <statTrak 0|1>
//   k <definition> <name>
//
// The native side has no JSON reader, and a container's pool is thousands of
// numbers: one record per line keeps this file to a sscanf and a switch.

#include "inventory/containers.h"

#include "diagnostics/log.h"
#include "inventory/armory_inventory.h"

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <random>

namespace
{
    std::mutex g_mutex;
    std::vector<Containers::Entry> g_entries;
    uint64_t g_lastReadMs = 0;
    size_t   g_lastBytes = 0;

    constexpr uint64_t REFRESH_INTERVAL_MS = 2000;

    // The rest of the line, from the nth token on ("Kilowatt Case").
    std::string RestOfLine(const std::string& line, int skipTokens)
    {
        int tokens = 0;
        for (size_t i = 0; i < line.size(); ++i)
        {
            if (line[i] == ' ')
            {
                ++tokens;
                if (tokens == skipTokens) return line.substr(i + 1);
            }
        }

        return std::string{};
    }

    void ParseFile(const std::string& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
        {
            Log("[containers] %s not readable yet - the Armory writes it on its next projection", path.c_str());
            return;
        }

        std::vector<Containers::Entry> entries;
        Containers::Entry current;
        int pendingPool = 0;
        int pendingRare = 0;

        std::string line;
        while (std::getline(file, line))
        {
            if (line.empty() || line[0] == '#') continue;

            const char kind = line[0];

            if (kind == 'c')
            {
                if (current.definition)
                    entries.push_back(current);

                current = Containers::Entry{};
                int souvenir = 0;

                char name[192]{};
                const int read = sscanf_s(line.c_str(), "c %hu %d %d %d %191[^\n]",
                    &current.definition, &souvenir, &pendingPool, &pendingRare,
                    name, static_cast<unsigned>(sizeof(name)));

                if (read < 4)
                {
                    Log("[containers] a container line could not be read: %s", line.c_str());
                    current = Containers::Entry{};
                    pendingPool = pendingRare = 0;
                    continue;
                }

                (void)name;
                current.souvenir = souvenir != 0;
                current.name = read >= 5 ? RestOfLine(line, 4) : std::string{};
                continue;
            }

            if (kind == 'p' || kind == 'r')
            {
                unsigned short definition = 0;
                int paintKit = 0;
                int tier = 1;
                float minFloat = 0.0f;
                float maxFloat = 1.0f;
                int statTrak = 0;

                if (sscanf_s(line.c_str(), "%*c %hu %d %d %f %f %d",
                        &definition, &paintKit, &tier, &minFloat, &maxFloat, &statTrak) != 6)
                    continue;

                Containers::Drop drop;
                drop.definition = definition;
                drop.paintKit = paintKit;
                drop.tier = tier;
                drop.minFloat = minFloat;
                drop.maxFloat = maxFloat;
                drop.statTrak = statTrak != 0;

                if (kind == 'p' && pendingPool > 0)
                {
                    current.pool.push_back(drop);
                    --pendingPool;
                }
                else if (kind == 'r' && pendingRare > 0)
                {
                    current.rare.push_back(drop);
                    --pendingRare;
                }

                continue;
            }

            // A key line: keys are plain items and need no table here.
        }

        if (current.definition)
            entries.push_back(current);

        std::lock_guard<std::mutex> lock(g_mutex);
        g_entries.swap(entries);

        int drops = 0;
        for (const Containers::Entry& entry : g_entries)
            drops += static_cast<int>(entry.pool.size() + entry.rare.size());

        Log("[containers] %zu containers, %d drops read from %s",
            g_entries.size(), drops, path.c_str());
    }
}

namespace Containers
{
    void Refresh()
    {
        const uint64_t now = GetTickCount64();

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_lastReadMs != 0 && now - g_lastReadMs < REFRESH_INTERVAL_MS)
                return;
            g_lastReadMs = now;
        }

        const std::string path = ArmoryInventory::BridgeDirectory() + "armory-containers.txt";

        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &attributes))
            return;

        const size_t bytes = static_cast<size_t>(attributes.nFileSizeLow);

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_entries.empty() && bytes == g_lastBytes)
                return;
        }

        ParseFile(path);

        std::lock_guard<std::mutex> lock(g_mutex);
        g_lastBytes = bytes;
        g_lastReadMs = now;
    }

    void Initialize()
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_lastReadMs = 0;
            g_lastBytes = 0;
        }

        Refresh();
    }

    bool Find(uint16_t definition, Entry& out)
    {
        if (!definition) return false;

        Refresh();

        std::lock_guard<std::mutex> lock(g_mutex);
        for (const Entry& entry : g_entries)
        {
            if (entry.definition != definition) continue;
            out = entry;
            return true;
        }

        return false;
    }

    bool Roll(uint16_t definition, Rolled& out)
    {
        Entry entry;
        if (!Find(definition, entry)) return false;
        if (entry.pool.empty()) return false;

        static thread_local std::mt19937 rng{ std::random_device{}() };
        std::uniform_real_distribution<double> unit(0.0, 1.0);

        const Drop* picked = nullptr;
        bool rare = false;

        if (!entry.rare.empty() && unit(rng) < 0.0026)
        {
            const size_t index = static_cast<size_t>(unit(rng) * entry.rare.size());
            picked = &entry.rare[std::min(entry.rare.size() - 1, index)];
            rare = true;
        }
        else
        {
            // Valve's published tier odds, weighted over the tiers this container
            // actually holds. Tier numbers are the Bridge's: 1-3 mil-spec grade
            // and below, 4 restricted, 5 classified, 6 covert (knives, gloves).
            auto oddsFor = [](int tier) -> double
            {
                if (tier >= 6) return 0.0064;
                if (tier == 5) return 0.032;
                if (tier == 4) return 0.1598;
                return 0.7992;
            };

            double total = 0.0;
            for (const Drop& drop : entry.pool)
                total += oddsFor(drop.tier);

            if (total <= 0.0) return false;

            double roll = unit(rng) * total;
            int tier = entry.pool.front().tier;

            for (const Drop& drop : entry.pool)
            {
                roll -= oddsFor(drop.tier);
                if (roll <= 0.0)
                {
                    tier = drop.tier;
                    break;
                }
            }

            std::vector<const Drop*> sameTier;
            for (const Drop& drop : entry.pool)
            {
                if (drop.tier == tier) sameTier.push_back(&drop);
            }

            if (sameTier.empty())
            {
                for (const Drop& drop : entry.pool) sameTier.push_back(&drop);
            }

            const size_t index = static_cast<size_t>(unit(rng) * sameTier.size());
            picked = sameTier[std::min(sameTier.size() - 1, index)];
        }

        if (!picked) return false;

        out = Rolled{};
        out.container = entry.definition;
        out.definition = picked->definition;
        out.paintKit = picked->paintKit;
        out.rarity = picked->tier;
        out.rare = rare;

        const float span = picked->maxFloat > picked->minFloat
            ? picked->maxFloat - picked->minFloat
            : 0.0f;
        const float wear = picked->minFloat + span * static_cast<float>(unit(rng));
        out.wear = std::min(1.0f, std::max(0.0f, wear));

        out.seed = 1 + static_cast<int>(unit(rng) * 1000.0);
        if (out.seed > 1000) out.seed = 1000;

        // A Souvenir is never StatTrak, and a knife or a glove is never a
        // Souvenir: those qualities are the weapon finishes' own.
        const bool weapon = out.definition < 500;
        out.souvenir = entry.souvenir && weapon;
        out.statTrak = !out.souvenir && picked->statTrak && unit(rng) < 0.1;

        return true;
    }
}
