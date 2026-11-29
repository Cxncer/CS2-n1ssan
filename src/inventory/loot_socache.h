#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "inventory/attachments.h"

namespace LootSOCache
{
    enum class CreateResult { Ok, AlreadyExists, InventoryNotReady, Failed };

    // The high bits of an Armory item id (ArmoryInventory::StableIdFor). CS2
    // orders the inventory by item id, and it compares ids as signed 64-bit:
    // with bit 63 set every Armory item sorted below every Valve item, however
    // high its position - the "N1ssan is at the bottom" report. This value is
    // Lootline's ID_BASE for the same reason.
    inline constexpr uint64_t ARMORY_ID_BASE = 0x7000000000000000ull;
    // Builds before v7.33 used 0x9000000000000000; their objects and their
    // delivered record are still recognised so an update neither duplicates the
    // profile nor re-badges it.
    inline constexpr uint64_t ARMORY_ID_BASE_LEGACY = 0x9000000000000000ull;
    inline constexpr uint64_t ARMORY_ID_PREFIX_MASK = 0xF000000000000000ull;

    // CS2's pickup methods: the low bits of a NEW item's position are this, not
    // a slot (Lootline game_inventory.h:66, "1 dropped ... 4 purchased, 5 found
    // in crate"). Anything else there is not a pickup CS2 knows.
    inline constexpr int PICKUP_PURCHASED = 4;
    // What the Game Coordinator sends for a crate drop. CS2's weapon-case popup
    // runs a six-second timer that ends the reveal with "unable to retrieve
    // your item" unless an inventory update brings a new unacknowledged item
    // with this pickup - which is why a drop made as PICKUP_PURCHASED never
    // revealed (Lootline unboxer.cpp:383).
    inline constexpr int PICKUP_FOUND_IN_CRATE = 5;

    struct NewItem {
        uint64_t id;
        uint16_t definition;
        int      quality;
        int      rarity;
        int      paintKit;
        int      seed;
        float    wear;
        int      statTrak;  // -1 = none
        int      stickerKit = 0;
        // A graffiti's spray pattern lives in "sticker slot 0 id" too; a music
        // kit carries its anthem in "music id". An unsealed graffiti (1349)
        // additionally needs charges, or CS2 offers nothing to equip, and the
        // colour variant in "spray tint id" - CS2 builds the card's image from
        // kit + tint, so a tinted graffiti without it shows no preview.
        int      musicKit = 0;
        int      spraysRemaining = 0;
        int      sprayTint = 0;   // 1-19, 0 = the pattern's default colour
        int      keychain = 0;
        int      keychainSeed = 0;
        // A Sticker Slab's sealed sticker; 0 for every other charm.
        int      keychainSticker = 0;
        // Stickers and charm on a weapon. Empty for every other item.
        Attachments::Set attachments;
        // The Storage Unit an item is inside ("casket item id low/high"), 0 =
        // the inventory. CS2 lists a stored item inside that unit, not on the
        // grid, so a stored item is made again with it.
        uint64_t casketId = 0;
        // A Charm Detachment Pack shows how many detachments it gives in
        // "items count"; a Storage Unit shows its stored-item count there.
        int      itemsCount = 0;
        uint32_t modificationDate = 0;   // a named unit's label date, 0 = unset
        // CS2 attribute 75, "Tradable After" (unix seconds), 0 = no date. A
        // container drop carries the seven days Valve puts on a new item.
        uint32_t tradableAfter = 0;
        // How the item arrived (Lootline game_inventory.cpp:1196): > 0 makes
        // it arrive NEW - its position is NEW_ITEM_FLAG | pickup until CS2
        // acknowledges it. 0 = a plain position from NextPosition().
        int      pickup = 0;
        // How the item arrived. CS2's case popup keeps a six-second timer that
        // ends the reveal with "unable to retrieve your item" unless an
        // inventory update brings a new found-in-crate item, which is what the
        // Game Coordinator sends for a real opening: 8 = found_in_crate.
        int      origin = 0;
        // A Storage Unit's label (its Armory name). Empty = no label.
        std::string customName;
    };

    bool Initialize();
    bool WaitForInventory(int timeoutMs = 2000);
    // Lootline's GameInv::InventoryReady (game_inventory.cpp:1169): the local
    // shared object cache exposes an economy item type cache. Nothing is created
    // or read from the cache before that.
    bool InventoryReady();
    CreateResult Create(const NewItem& item);
    bool HasItem(uint64_t id);
    // The item object (C_EconItemView) behind a managed id, or null.
    void* Find(uint64_t id);
    // The definition the cache holds for an id - what CS2 will draw for it.
    // False when the item is not there.
    bool ReadDefinition(uint64_t id, uint16_t& out);
    bool ReadAttachments(uint64_t id, Attachments::Set& out);
    // Rewrites the sticker slots and charm of an item that stays in the cache.
    bool SyncAttachments(uint64_t id, const Attachments::Set& attachments);
    bool NotifyUpdated(uint64_t id);
    // Rewrites a Storage Unit's "items count" (and "modification date" when a
    // value is given) and tells the inventory, so the card's count follows the
    // Armory's stored set without recreating the unit.
    bool SetCasketInfo(uint64_t id, int itemsCount, uint32_t modificationDate);
    // Detaches a managed item from the local inventory. `destruct` frees the
    // object too; a caller that just handed the object to a UI that may still
    // hold it passes false, leaving the object itself alone.
    bool Remove(uint64_t id, bool destruct = true);
    bool GetIdsByPrefix(uint64_t prefix, uint64_t mask, std::vector<uint64_t>& ids);
    uint32_t NextPosition();
    // CS2's new-item popup acknowledging an item: give it a real position and
    // tell the inventory, the way the Game Coordinator's answer does (Lootline
    // GameInv::Acknowledge). `wasNew` = it still carried the "new" bit.
    bool Acknowledge(uint64_t id, bool& wasNew);
    // Gives every Armory item that has been NEW for `graceMs` its real position
    // (Acknowledge, oldest item first), so the newest lands on top of the grid.
    // CS2 only clears the new bit through its own popup, and an item that keeps
    // it has no slot of its own: those items sat below every Valve item for
    // ever. Returns how many were acknowledged. Main thread only.
    int AcknowledgeSettledNew(uint64_t graceMs);
    // The name tag popup's Remove: clears the item's name and tells the
    // inventory (Lootline's name job with an empty name).
    bool ClearCustomName(uint64_t id);
    // The label an item carries right now (CS2's rename writes it too, not just
    // the Armory). False when the item or the field could not be read, or when
    // what is there does not read as a name.
    bool ReadCustomName(uint64_t id, std::string& out);
    // Write a label onto an item that is already in the cache.
    bool SetCustomNameById(uint64_t id, const std::string& name);
}