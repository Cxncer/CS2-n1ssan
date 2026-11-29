#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The drop tables of the containers the Armory puts in the player's inventory.
//
// The Armory no longer opens a case: CS2's own Unlock button does, and the
// Steam Game Coordinator that would normally answer it has never heard of these
// items. So the runtime answers instead, rolling from the table the Bridge
// writes next to the inventory projection (`armory-containers.txt`, built from
// ByMykel's crates feed by `build-container-catalogue.mjs`).
//
// Ported from Lootline 1.5.5 (unboxer.cpp RollDropLocked): the same tier odds,
// a float inside the finish's own range, a 1-1000 pattern seed, StatTrak about
// one time in ten and never on a Souvenir.
namespace Containers
{
    struct Drop
    {
        uint16_t definition = 0;
        int      paintKit = 0;
        int      tier = 1;
        float    minFloat = 0.0f;
        float    maxFloat = 1.0f;
        bool     statTrak = false;
    };

    struct Entry
    {
        uint16_t definition = 0;
        bool     souvenir = false;
        std::string name;
        std::vector<Drop> pool;
        std::vector<Drop> rare;
    };

    struct Rolled
    {
        uint16_t container = 0;
        uint16_t definition = 0;
        int      paintKit = 0;
        int      rarity = 1;
        float    wear = 0.0f;
        int      seed = 0;
        bool     statTrak = false;
        bool     souvenir = false;
        bool     rare = false;
    };

    // Re-reads the file when it changed (throttled). Any thread.
    void Refresh();

    // Starts the file watcher and loads the tables once.
    void Initialize();

    // The container a definition names. False when it is not one of ours.
    bool Find(uint16_t definition, Entry& out);

    // One opening. False only when the definition has no openable pool.
    bool Roll(uint16_t definition, Rolled& out);
}
