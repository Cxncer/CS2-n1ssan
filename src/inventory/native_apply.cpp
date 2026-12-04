// n1ssan-dll / src/inventory/native_apply.cpp
//
// CS2's own inventory applies the Armory's stickers and charms.
//
// Ported from Lootline 1.5.2 (source/chadware2/features/unboxer/* and
// source/chadware2/features/skinchanger/*), which does the same for its own
// items and is the only known way to make the game's "use this sticker on that
// gun" popups finish for items the Steam Game Coordinator does not know:
//
//   * InventoryAPI.UseTool(toolId, itemId) is the Panorama script call CS2's
//     inventory popups make when the player uses one item on another. Hooked
//     here, so a request that involves Armory items is answered locally instead
//     of being sent to Valve - an unanswered request is the spinning circle.
//   * what the player chose in the popup (sticker slot, offset x/y, rotation,
//     wear; charm offset x/y/z) lives in client.dll globals that
//     CEconTool_Sticker / CEconTool_Keychain write; it is read at that moment.
//   * the work itself happens on the game's main thread, in panorama's
//     CUIEngine::RunFrame - the only thread panorama accepts events from. The
//     attributes are written there, the item is announced as updated the way a
//     Game Coordinator update announces it, the used-up sticker / charm item is
//     removed, and Panorama is told the customization finished.
//
// The apply is still CS2's: the player picks the sticker, the slot and the
// position in the game's own UI. Nothing here starts an apply of its own.

#include "inventory/native_apply.h"
#include "inventory/hde64.h"

#include "diagnostics/log.h"
#include "hooks/frame_stage.h"
#include "hooks/local_spray.h"
#include "hooks/minhook_dynamic.h"
#include "inventory/armory_inventory.h"
#include "inventory/attachments.h"
#include "inventory/containers.h"
#include "inventory/loot_patterns.h"
#include "inventory/loot_socache.h"
#include "inventory/runtime_mode.h"
#include "inventory/tools.h"
#include "memory/scanner.h"

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <vector>

namespace NativeApply
{
    namespace
    {
        constexpr uint16_t DEF_STICKER = 1209;    // "Sticker" items the Armory projects
        constexpr uint16_t DEF_KEYCHAIN = 1355;   // "Charm" items the Armory projects
        // Every patch is the one #CSGO_Tool_Patch; which patch it is lives in
        // the same "sticker slot 0 id" a sticker uses (Lootline: NewItem.stickerKit
        // "stickers / patches / graffiti"). Applied to an agent, a patch is
        // stored in one of that agent's three sticker slots.
        constexpr uint16_t DEF_PATCH = 4609;

        // CMsgGCItemCustomizationNotification types plus the names CS2's
        // Panorama handler knows them by.
        constexpr int NOTIFICATION_STICKER_APPLY = 1086;    // "sticker_apply"
        constexpr int NOTIFICATION_KEYCHAIN_APPLY = 1091;   // "keychain_apply"
        constexpr int NOTIFICATION_PATCH_APPLY = 1090;      // "patch_apply"
        // The scrape / take-off answers. A sticker that is scraped away and a
        // patch that is pulled off are different popups, and each waits for its
        // own name (Lootline unboxer.cpp:67-69).
        constexpr int NOTIFICATION_STICKER_REMOVE = 1053;   // "sticker_remove"
        constexpr int NOTIFICATION_PATCH_REMOVE = 1089;     // "patch_remove"
        // items_game: max_num_patches = 3. An agent has three patch slots, and
        // CS2 numbers them in the same "sticker slot N id" attributes.
        constexpr int PATCH_SLOTS = 3;

        constexpr uint64_t RETRY_INTERVAL_MS = 2000;
        constexpr int MAX_ATTEMPTS = 60;
        // The popup closes its own "applying" step first; the item follows a
        // moment later, like the Game Coordinator's answer does.
        constexpr uint64_t APPLY_DELAY_MS = 250;
        // A case open: the reel starts as soon as the Unlock button is pressed,
        // and a real Game Coordinator answer takes about this long (Lootline's
        // OPEN_RESULT_DELAY_MS, unboxer.cpp:50).
        constexpr uint64_t OPEN_RESULT_DELAY_MS = 700;
        // "crate_unlock": the notification CS2's case popup waits for. Without
        // it the reel spins for ever, exactly like the patch popup did.
        constexpr int NOTIFICATION_UNLOCK_CRATE = 1007;
        // CS2's item origin for a case drop.
        constexpr int ORIGIN_FOUND_IN_CRATE = 8;

        using ScriptFn = void(__fastcall*)(void* api, const char* toolId, const char* itemId);
        // InventoryAPI.WearItemSticker(itemId, slot, wear): CS2's scraping and
        // its "take the sticker off". 0-100 scrapes the sticker to that much
        // wear, anything above 100 takes it off (Lootline hooks.cpp:263).
        using WearStickerFn = bool(__fastcall*)(void* api, const char* itemId, int slot, int wear);
        using AllocFn = void* (__fastcall*)(size_t size);
        using SetStringFn = void(__fastcall*)(void* field, const char* text);
        using DispatchFn = bool(__fastcall*)(void* engine, void** eventPointer);
        using RunFrameFn = void(__fastcall*)(void* engine);

        ScriptFn g_originalUseTool = nullptr;
        WearStickerFn g_originalWearSticker = nullptr;
        std::atomic_bool g_installed{ false };
        std::atomic<uint64_t> g_hookCalls{ 0 };
        std::atomic_bool g_inHook{ false };
        std::atomic_bool g_inJobs{ false };
        // Set while the local pawn is dead inside a match. A queued apply was
        // built from an item view read before the death; the entity and view it
        // names can be gone by the time the job runs.
        std::atomic_bool g_loadoutQuiet{ false };
        std::atomic<uint64_t> g_lastAttemptMs{ 0 };
        int g_attempts = 0;
        char g_lastError[160]{};

        // ---- module helpers ----

        struct Section
        {
            uint8_t* start = nullptr;
            size_t   size = 0;
            bool     executable = false;
        };

        constexpr int MAX_SECTIONS = 64;

        struct SectionList
        {
            Section entries[MAX_SECTIONS]{};
            int     count = 0;
        };

        // Plain storage only: a function with __try may not unwind objects.
        bool EnumerateSections(const ModuleInfo& mod, SectionList& out)
        {
            out = SectionList{};

            __try
            {
                const auto* base = reinterpret_cast<const uint8_t*>(mod.base);
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic != IMAGE_DOS_SIGNATURE)
                    return false;

                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
                if (nt->Signature != IMAGE_NT_SIGNATURE)
                    return false;

                const auto* section = IMAGE_FIRST_SECTION(nt);
                for (unsigned i = 0; i < nt->FileHeader.NumberOfSections && out.count < MAX_SECTIONS;
                    ++i, ++section)
                {
                    const size_t size = section->Misc.VirtualSize
                        ? section->Misc.VirtualSize : section->SizeOfRawData;
                    if (size < 16)
                        continue;

                    out.entries[out.count].start = const_cast<uint8_t*>(base + section->VirtualAddress);
                    out.entries[out.count].size = size;
                    out.entries[out.count].executable =
                        (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
                    ++out.count;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }

            return out.count > 0;
        }

        // Every standalone zero-terminated copy of `name` in the module's
        // initialized data. Standalone means a NUL starts it: a copy that ends
        // at the same NUL but starts inside a longer string ("...RemoveKeychain")
        // is a different address, nothing loads it, and taking it for the name
        // left the registration scan with no reference at all (2026-11-25: the
        // RemoveKeychain hook was reported missing for exactly that reason).
        int FindModuleStrings(const ModuleInfo& module, const char* name, uintptr_t* out, int max)
        {
            if (!out || max <= 0)
                return 0;

            SectionList sections;
            if (!EnumerateSections(module, sections))
                return 0;

            const size_t length = std::strlen(name) + 1;
            int found = 0;

            for (int index = 0; index < sections.count && found < max; ++index)
            {
                const Section& section = sections.entries[index];
                if (section.executable || section.size < length)
                    continue;

                __try
                {
                    for (size_t i = 0; i + length <= section.size && found < max; ++i)
                    {
                        if (section.start[i] != static_cast<uint8_t>(name[0]))
                            continue;
                        if (std::memcmp(section.start + i, name, length) != 0)
                            continue;
                        if (i > 0 && section.start[i - 1] != 0)
                            continue;   // the tail of a longer string, not the name

                        out[found++] = reinterpret_cast<uintptr_t>(section.start + i);
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    continue;
                }
            }

            return found;
        }

        // The first copy, for the callers that only need one.
        uintptr_t FindModuleString(const ModuleInfo& module, const char* name)
        {
            uintptr_t first = 0;
            return FindModuleStrings(module, name, &first, 1) > 0 ? first : 0;
        }

        // A Panorama script API function by its registered name. The client
        // registers each one as "lea rdx, [function] ; lea rcx, [name]".
        // The function one registered name address loads, the way the client
        // registers an InventoryAPI native: "lea rdx, [function] ; lea rcx, [name]".
        uintptr_t ResolveRegistration(const ModuleInfo& client, const SectionList& sections,
            uintptr_t text)
        {
            for (int index = 0; index < sections.count; ++index)
            {
                const Section& section = sections.entries[index];
                if (!section.executable || section.size < 16)
                    continue;

                __try
                {
                    for (size_t i = 0; i + 7 <= section.size; ++i)
                    {
                        const uint8_t* p = section.start + i;
                        if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x0D)   // lea rcx, [rip + name]
                            continue;

                        int32_t displacement = 0;
                        std::memcpy(&displacement, p + 3, sizeof(displacement));
                        if (reinterpret_cast<uintptr_t>(p + 7 + displacement) != text)
                            continue;

                        if (i < 7)
                            continue;

                        const uint8_t* previous = p - 7;                     // lea rdx, [rip + function]
                        if (previous[0] != 0x48 || previous[1] != 0x8D || previous[2] != 0x15)
                            continue;

                        std::memcpy(&displacement, previous + 3, sizeof(displacement));
                        const uintptr_t function =
                            reinterpret_cast<uintptr_t>(previous + 7 + displacement);

                        if (client.inside(function))
                            return function;
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    continue;
                }
            }

            return 0;
        }

        uintptr_t ResolveScriptFunction(const ModuleInfo& client, const char* name)
        {
            uintptr_t names[8]{};
            const int count = FindModuleStrings(client, name, names, 8);
            if (!count)
                return 0;

            SectionList sections;
            if (!EnumerateSections(client, sections))
                return 0;

            for (int n = 0; n < count; ++n)
            {
                const uintptr_t function = ResolveRegistration(client, sections, names[n]);
                if (function)
                    return function;
            }

            return 0;
        }

        // A wider net than ResolveScriptFunction, for the functions whose
        // registration does not put "lea rdx" seven bytes before "lea rcx":
        // every rip-relative load of the name in client.dll's code is paired
        // with the nearest rip-relative load of a code address just before it.
        uintptr_t ResolveScriptFunctionLoose(const ModuleInfo& client, const char* name)
        {
            uintptr_t names[8]{};
            const int nameTotal = FindModuleStrings(client, name, names, 8);
            if (!nameTotal)
                return 0;

            SectionList sections;
            if (!EnumerateSections(client, sections))
                return 0;

            struct CodeRef { uintptr_t at; uintptr_t target; };
            CodeRef codeRefs[128]{};
            int codeCount = 0;
            uintptr_t nameRefs[32]{};
            int nameCount = 0;

            for (int index = 0; index < sections.count && nameCount < 32; ++index)
            {
                const Section& section = sections.entries[index];
                if (!section.executable || section.size < 16)
                    continue;

                __try
                {
                    for (size_t i = 0; i + 7 <= section.size; ++i)
                    {
                        const uint8_t* p = section.start + i;
                        if (p[0] != 0x48 || p[1] != 0x8D)
                            continue;
                        if ((p[2] & 0xC7) != 0x05)   // mod=00, rm=101: rip-relative
                            continue;

                        int32_t displacement = 0;
                        std::memcpy(&displacement, p + 3, sizeof(displacement));
                        const uintptr_t target =
                            reinterpret_cast<uintptr_t>(p + 7 + displacement);

                        bool isName = false;
                        for (int n = 0; n < nameTotal; ++n)
                        {
                            if (target == names[n])
                            {
                                isName = true;
                                break;
                            }
                        }

                        if (isName)
                        {
                            if (nameCount < 32)
                                nameRefs[nameCount++] = reinterpret_cast<uintptr_t>(p);
                            continue;
                        }

                        if (client.inside(target) && codeCount < 128)
                            codeRefs[codeCount++] = { reinterpret_cast<uintptr_t>(p), target };
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    continue;
                }
            }

            uintptr_t best = 0;
            uintptr_t bestDistance = 0;

            for (int n = 0; n < nameCount; ++n)
            {
                for (int c = 0; c < codeCount; ++c)
                {
                    // A registration loads the function, then the name.
                    if (codeRefs[c].at >= nameRefs[n] || nameRefs[n] - codeRefs[c].at > 0x40)
                        continue;

                    const uintptr_t distance = nameRefs[n] - codeRefs[c].at;
                    if (!best || distance < bestDistance)
                    {
                        best = codeRefs[c].target;
                        bestDistance = distance;
                    }
                }
            }

            if (!best)
                Log("[use-tool] %s: loose registration scan found no code pointer (copies=%d, name loads=%d, code loads=%d)",
                    name, nameTotal, nameCount, codeCount);

            return best;
        }

        // ---- the popup's placement ----

        const int32_t* g_stickerSlot = nullptr;
        const float*   g_stickerOffsetX = nullptr;
        const float*   g_stickerOffsetY = nullptr;
        const float*   g_stickerRotation = nullptr;
        const float*   g_stickerWear = nullptr;
        const float*   g_keychainOffsetX = nullptr;
        const float*   g_keychainOffsetY = nullptr;
        const float*   g_keychainOffsetZ = nullptr;

        bool Bytes(const uint8_t* at, const uint8_t* expected, size_t count)
        {
            return std::memcmp(at, expected, count) == 0;
        }

        template <typename T>
        T* RipTarget(const uint8_t* instruction, size_t displacementAt,
            size_t instructionLength, const ModuleInfo& client)
        {
            int32_t displacement = 0;
            std::memcpy(&displacement, instruction + displacementAt, sizeof(displacement));
            const uintptr_t target =
                reinterpret_cast<uintptr_t>(instruction + instructionLength + displacement);
            if (!target || !client.inside(target))
                return nullptr;
            return reinterpret_cast<T*>(target);
        }

        void ResolvePlacement(const ModuleInfo& client)
        {
            static constexpr uint8_t slotOpcode[] = { 0x8B, 0x05 };
            static constexpr uint8_t floatOpcode[] = { 0xF3, 0x0F, 0x10, 0x05 };

            const uintptr_t stickerRaw = ScanPattern(client, LootPatterns::StickerPlacement);
            Log("[use-tool] placement probe: sticker signature=%s", stickerRaw ? "FOUND" : "MISSING");
            if (stickerRaw)
            {
                const auto* p = reinterpret_cast<const uint8_t*>(stickerRaw);

                __try
                {
                    if (Bytes(p + 0x05, slotOpcode, sizeof(slotOpcode)))
                        g_stickerSlot = RipTarget<int32_t>(p + 0x05, 2, 6, client);
                    if (Bytes(p + 0x1C, floatOpcode, sizeof(floatOpcode)))
                        g_stickerOffsetX = RipTarget<float>(p + 0x1C, 4, 8, client);
                    static constexpr uint8_t floatOpcodeY[] = { 0xF3, 0x0F, 0x10, 0x0D };
                    if (Bytes(p + 0x35, floatOpcodeY, sizeof(floatOpcodeY)))
                        g_stickerOffsetY = RipTarget<float>(p + 0x35, 4, 8, client);
                    if (Bytes(p + 0x4C, floatOpcode, sizeof(floatOpcode)))
                        g_stickerRotation = RipTarget<float>(p + 0x4C, 4, 8, client);
                    if (Bytes(p + 0x62, floatOpcode, sizeof(floatOpcode)))
                        g_stickerWear = RipTarget<float>(p + 0x62, 4, 8, client);
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }

            const uintptr_t keychainRaw = ScanPattern(client, LootPatterns::KeychainPlacement);
            Log("[use-tool] placement probe: keychain signature=%s", keychainRaw ? "FOUND" : "MISSING");
            if (keychainRaw)
            {
                const auto* p = reinterpret_cast<const uint8_t*>(keychainRaw);

                __try
                {
                    if (Bytes(p, floatOpcode, sizeof(floatOpcode)))
                        g_keychainOffsetX = RipTarget<float>(p, 4, 8, client);
                    static constexpr uint8_t floatOpcodeY[] = { 0xF3, 0x0F, 0x10, 0x0D };
                    if (Bytes(p + 0x27, floatOpcodeY, sizeof(floatOpcodeY)))
                        g_keychainOffsetY = RipTarget<float>(p + 0x27, 4, 8, client);
                    if (Bytes(p + 0x40, floatOpcode, sizeof(floatOpcode)))
                        g_keychainOffsetZ = RipTarget<float>(p + 0x40, 4, 8, client);
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }
        }

        struct PlacementValues
        {
            float offsetX = 0.0f;
            float offsetY = 0.0f;
            float offsetZ = 0.0f;
            float rotation = 0.0f;
            float wear = 0.0f;
        };

        // Where CS2's sticker popup placed it: the position its placement is
        // relative to, plus the free-placement values.
        bool ReadStickerPlacement(int& slot, PlacementValues& out)
        {
            slot = -1;
            out = PlacementValues{};

            if (!g_stickerSlot || !g_stickerOffsetX || !g_stickerOffsetY ||
                !g_stickerRotation || !g_stickerWear)
                return false;

            __try
            {
                slot = *g_stickerSlot;
                out.offsetX = *g_stickerOffsetX;
                out.offsetY = *g_stickerOffsetY;
                out.rotation = *g_stickerRotation;
                out.wear = *g_stickerWear;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                slot = -1;
                out = PlacementValues{};
                return false;
            }
        }

        bool ReadKeychainPlacement(PlacementValues& out)
        {
            out = PlacementValues{};

            if (!g_keychainOffsetX || !g_keychainOffsetY || !g_keychainOffsetZ)
                return false;

            __try
            {
                out.offsetX = *g_keychainOffsetX;
                out.offsetY = *g_keychainOffsetY;
                out.offsetZ = *g_keychainOffsetZ;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                out = PlacementValues{};
                return false;
            }
        }

        // ---- the customization notification ----

        // Just enough of an x86-64 decoder to walk the Game Coordinator's reply
        // handler: the forms that appear there (mov / movzx / lea / call / test /
        // jcc / stack and register moves). An instruction it does not know ends
        // the walk, so a shifted handler leaves the notification off instead of
        // resolving a wrong pointer.
        struct Decoded
        {
            unsigned length = 0;
            uint8_t  opcode = 0;
            uint8_t  opcode2 = 0;
            bool     rexW = false;
            bool     rexB = false;
            bool     hasModrm = false;
            uint8_t  mod = 0;
            uint8_t  reg = 0;
            uint8_t  rm = 0;
            bool     ripRelative = false;
            bool     hasDisp32 = false;
            int32_t  disp32 = 0;
            uint32_t imm32 = 0;
        };

        bool Decode(const uint8_t* code, size_t available, Decoded& out)
        {
            out = Decoded{};

            // HDE64 is the same instruction-length decoder used by Lootline's
            // working notification resolver. It understands the full x64
            // instruction set encountered in current CS2 reply handlers.
            // HDE may inspect up to 15 bytes, so never call it near the scan
            // window boundary without a complete instruction buffer.
            if (!code || available < 15)
                return false;

            hde64s instruction{};
            const unsigned length = hde64_disasm(code, &instruction);
            if (length == 0 || (instruction.flags & F_ERROR))
                return false;

            out.length = length;
            out.opcode = instruction.opcode;
            out.opcode2 = instruction.opcode2;
            out.rexW = instruction.rex_w != 0;
            out.rexB = instruction.rex_b != 0;
            out.hasModrm = (instruction.flags & F_MODRM) != 0;
            out.mod = instruction.modrm_mod;
            out.reg = instruction.modrm_reg;
            out.rm = instruction.modrm_rm;
            out.hasDisp32 = (instruction.flags & F_DISP32) != 0;
            out.disp32 = static_cast<int32_t>(instruction.disp.disp32);
            out.ripRelative = out.hasModrm && instruction.modrm_mod == 0 &&
                instruction.modrm_rm == 5 && (instruction.flags & F_SIB) == 0;
            if (instruction.flags & F_IMM32)
                out.imm32 = instruction.imm.imm32;

            return true;
        }

        struct Notifier
        {
            void**          engine = nullptr;
            AllocFn         allocate = nullptr;
            const uint16_t* eventId = nullptr;
            void*           eventVtable = nullptr;
            SetStringFn     setString = nullptr;
            uint32_t        dispatchOffset = 0;
        };

        Notifier g_notifier;

        bool ResolveNotifier(const ModuleInfo& client)
        {
            const uintptr_t raw = ScanPattern(client, LootPatterns::CrateUnlockNotify);
            if (!raw)
            {
                Log("[use-tool] notification: CrateUnlockNotify signature not found");
                return false;
            }

            const auto* p = reinterpret_cast<const uint8_t*>(raw);

            // the engine global is the very first instruction (mov r14, [rip])
            Notifier found;
            found.engine = RipTarget<void*>(p, 3, 7, client);

            int phase = 0;
            const uint8_t* at = p;

            for (int count = 0; count < 64 && at < p + 0x100 && !found.setString; ++count)
            {
                Decoded decoded;
                const size_t offset = static_cast<size_t>(at - p);
                if (!Decode(at, 0x100 - offset, decoded))
                {
                    char bytes[64]{};
                    const size_t dumpCount = (std::min)(static_cast<size_t>(16), 0x100 - offset);
                    size_t used = 0;
                    for (size_t i = 0; i < dumpCount && used + 4 < sizeof(bytes); ++i)
                    {
                        const int written = std::snprintf(
                            bytes + used, sizeof(bytes) - used, "%02X%s",
                            at[i], i + 1 == dumpCount ? "" : " ");
                        if (written <= 0) break;
                        used += static_cast<size_t>(written);
                    }
                    Log("[use-tool] notification: decode failed at instruction %d offset=0x%zX phase=%d bytes=[%s]",
                        count, offset, phase, bytes);
                    return false;
                }

                const uint8_t* next = at + decoded.length;

                switch (phase)
                {
                case 0:   // mov ecx, 30h - the event's size
                    if (decoded.opcode == 0xB9 && decoded.imm32 == 0x30)
                        phase = 1;
                    break;

                case 1:   // mov r64, [rax + disp32] - the engine's dispatch slot
                    if (decoded.opcode == 0x8B && decoded.rexW && !decoded.rexB &&
                        decoded.mod == 2 && decoded.rm == 0 && decoded.hasDisp32)
                    {
                        found.dispatchOffset = static_cast<uint32_t>(decoded.disp32);
                        phase = 2;
                    }
                    break;

                case 2:   // call - the game's allocator
                    if (decoded.opcode == 0xE8)
                    {
                        found.allocate = reinterpret_cast<AllocFn>(
                            const_cast<uint8_t*>(next) + static_cast<int32_t>(decoded.imm32));
                        phase = 3;
                    }
                    break;

                case 3:   // movzx r32, word [rip + id] - the event's id
                    if (decoded.opcode2 == 0xB7 && decoded.ripRelative)
                    {
                        found.eventId = reinterpret_cast<const uint16_t*>(
                            const_cast<uint8_t*>(next) + decoded.disp32);
                        phase = 4;
                    }
                    break;

                case 4:   // lea r64, [rip + vtable]
                    if (decoded.opcode == 0x8D && decoded.rexW && decoded.ripRelative)
                    {
                        found.eventVtable = const_cast<uint8_t*>(next) + decoded.disp32;
                        phase = 5;
                    }
                    break;

                default:  // call - the engine's string setter
                    if (decoded.opcode == 0xE8)
                        found.setString = reinterpret_cast<SetStringFn>(
                            const_cast<uint8_t*>(next) + static_cast<int32_t>(decoded.imm32));
                    break;
                }

                at = next;
            }

            const auto inside = [&](const void* address)
            {
                return address && client.inside(reinterpret_cast<uintptr_t>(address));
            };

            if (!found.setString || !inside(found.engine) ||
                !inside(reinterpret_cast<const void*>(found.allocate)) ||
                !inside(found.eventId) || !inside(found.eventVtable) ||
                !inside(reinterpret_cast<const void*>(found.setString)))
            {
                Log("[use-tool] notification: the reply handler doesn't match (phase %d)", phase);
                return false;
            }

            if (found.dispatchOffset == 0 || found.dispatchOffset >= 0x1000 ||
                (found.dispatchOffset % 8) != 0)
            {
                Log("[use-tool] notification: the dispatch slot makes no sense (0x%X)",
                    found.dispatchOffset);
                return false;
            }

            g_notifier = found;

            Log("[use-tool] notification: engine=0x%p dispatch=vfunc %u eventId=%u",
                (void*)g_notifier.engine, g_notifier.dispatchOffset / 8,
                static_cast<unsigned>(*g_notifier.eventId));
            return true;
        }

        // Tells Panorama a customization finished, the way the Game Coordinator
        // reply handler tells it: a 0x30-byte event from the game's allocator
        // handed to the UI engine's dispatch. Main thread only.
        bool DispatchCustomization(int type, const char* typeName, uint64_t itemId)
        {
            if (!g_notifier.engine || !g_notifier.allocate || !g_notifier.eventId ||
                !g_notifier.eventVtable || !g_notifier.setString)
                return false;

            char idText[32]{};
            std::snprintf(idText, sizeof(idText), "%llu",
                static_cast<unsigned long long>(itemId));

            __try
            {
                void* engine = *g_notifier.engine;
                if (!engine)
                    return false;

                const auto dispatch = reinterpret_cast<DispatchFn>(
                    (*reinterpret_cast<void***>(engine))[g_notifier.dispatchOffset / 8]);
                if (!dispatch)
                    return false;

                auto* event = static_cast<uint8_t*>(g_notifier.allocate(0x30));
                if (!event)
                    return false;

                std::memset(event, 0, 0x30);
                *reinterpret_cast<void**>(event) = g_notifier.eventVtable;
                *reinterpret_cast<uint16_t*>(event + 0x08) = *g_notifier.eventId;
                *reinterpret_cast<uint64_t*>(event + 0x0C) = 0xFFFFFFFF00000000ull;
                *reinterpret_cast<int32_t*>(event + 0x28) = type;
                g_notifier.setString(event + 0x20, typeName);
                g_notifier.setString(event + 0x18, idText);

                void* eventPointer = event;
                const bool handled = dispatch(engine, &eventPointer);

                // Lootline's own contract (unboxer.cpp NotifyItemCustomization):
                // the event counts as sent once the engine has it - an event
                // nobody "handles" still reaches RegisterForUnhandledEvent.
                // `handled` gets its own line, because a popup that never hears
                // the answer keeps its spinner for ever.
                if (!handled)
                {
                    Log("[use-tool] popup notification sent (type %d \"%s\", item %llu): CS2 handled it = no",
                        type, typeName, static_cast<unsigned long long>(itemId));
                }

                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // ---- the game's main thread ----

        RunFrameFn g_originalRunFrame = nullptr;
        std::atomic_bool g_runFrameHooked{ false };
        std::atomic<uint64_t> g_lastRunFrameAttemptMs{ 0 };

        bool RunFrameHookedImpl()
        {
            return g_runFrameHooked.load(std::memory_order_acquire);
        }

        void ProcessJobs();

        // panorama's frame, on the game's main thread - the only thread panorama
        // accepts events from. Before the original, so the popup sees the result
        // in this very frame.
        void __fastcall HkRunFrame(void* engine)
        {
            // This is a vfunc of panorama's UI engine: whatever it does not
            // catch is unhandled by anyone, and the client goes down with it.
            // The 2026-11-23 21:17 session died on a call through a null
            // function pointer after a death, with the work below as the only
            // code of ours running on that thread at the time.
            //
            // No reentrancy check here: ProcessJobs already takes the flag with
            // an exchange, and a second check in front of it only turned a fault
            // into a queue that never drains again (the flag stays set, so the
            // guard below skips the pass forever, silently).
            if (!g_loadoutQuiet.load())
            {
                __try
                {
                    ProcessJobs();
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    // The pass owns the flag and only clears it on the way out,
                    // so it has to be given back here or nothing runs again.
                    g_inJobs.store(false);

                    static uint64_t lastFaultLogMs = 0;
                    const uint64_t nowMs = NowMs();

                    if (nowMs - lastFaultLogMs >= 5000)
                    {
                        lastFaultLogMs = nowMs;
                        Log("[use-tool] job pass faulted; the queue continues");
                    }
                }
            }

            // A NEW item has no slot of its own (the new bit lives in the same
            // field), so it stays below every item that has one until CS2
            // acknowledges it - which only happens through the game's own new
            // item popup. Waiting a moment keeps that popup honest, then every
            // settled item takes a real position.
            __try
            {
                LootSOCache::AcknowledgeSettledNew(3000);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }

            // The Armory's inventory work and Phase 7, in Lootline's order:
            // GameTick runs from panorama's frame, before the engine's own
            // (hooks.cpp:656-664). Never from inside the frame-stage callback,
            // which sits in the middle of CS2's net-update work.
            __try
            {
                ArmoryMainThreadTick();
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                static uint64_t lastArmoryFaultMs = 0;
                const uint64_t faultNowMs = NowMs();

                if (faultNowMs - lastArmoryFaultMs >= 5000)
                {
                    lastArmoryFaultMs = faultNowMs;
                    Log("[armory-inventory] main-thread tick faulted; the next frame retries");
                }
            }

            __try
            {
                OnlineMainThreadTick();
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                static uint64_t lastOnlineFrameFaultMs = 0;
                const uint64_t faultNowMs = NowMs();

                if (faultNowMs - lastOnlineFrameFaultMs >= 5000)
                {
                    lastOnlineFrameFaultMs = faultNowMs;
                    Log("[online] main-thread tick faulted; the next frame retries");
                }
            }

            // The Armory's own graffiti: the decals this runtime placed are kept
            // on the walls (and taken down when they fade) from the same frame.
            __try
            {
                LocalSpray::MainThreadTick();
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                static uint64_t lastSprayFaultMs = 0;
                const uint64_t nowMs = NowMs();

                if (nowMs - lastSprayFaultMs >= 5000)
                {
                    lastSprayFaultMs = nowMs;
                    Log("[spray] frame tick faulted; decals stay where they are");
                }
            }

            // The Storage Unit and charm popups only accept their answer from
            // this thread. Lootline sends casket_added / casket_removed /
            // keychain_remove from CUIEngine::RunFrame for the same reason.
            __try
            {
                Tools::MainThreadTick();
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                static uint64_t lastToolsFaultMs = 0;
                const uint64_t nowMs = NowMs();

                if (nowMs - lastToolsFaultMs >= 5000)
                {
                    lastToolsFaultMs = nowMs;
                    Log("[tools] frame tick faulted; the queue continues");
                }
            }

            if (g_originalRunFrame)
                g_originalRunFrame(engine);
        }

        bool TryInstallRunFrame(const ModuleInfo& client)
        {
            if (g_runFrameHooked.load())
                return true;

            if (!g_notifier.engine)
                return false;

            // A full pattern scan of panorama.dll: not once per frame.
            const uint64_t now = NowMs();
            const uint64_t previous = g_lastRunFrameAttemptMs.load();

            if (previous != 0 && now - previous < RETRY_INTERVAL_MS)
                return false;

            g_lastRunFrameAttemptMs.store(now);

            const ModuleInfo panorama = GetModule("panorama.dll");
            if (!panorama.valid())
                return false;

            const uintptr_t runFrame = ScanPattern(panorama, LootPatterns::UiEngineRunFrame);
            if (!runFrame)
                return false;

            void* engine = nullptr;
            __try
            {
                engine = *g_notifier.engine;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }

            if (!engine)
                return false;

            auto** vtable = *reinterpret_cast<void***>(engine);
            if (!vtable)
                return false;

            int slot = -1;

            for (int i = 0; i < 64; ++i)
            {
                if (reinterpret_cast<uintptr_t>(vtable[i]) == runFrame)
                {
                    slot = i;
                    break;
                }
            }

            if (slot < 0)
                return false;

            DWORD oldProtect = 0;
            if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
                return false;

            g_originalRunFrame = reinterpret_cast<RunFrameFn>(vtable[slot]);
            vtable[slot] = reinterpret_cast<void*>(&HkRunFrame);
            VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &oldProtect);

            g_runFrameHooked.store(true);
            Log("[use-tool] main thread: panorama CUIEngine::RunFrame vfunc %d (0x%p)", slot,
                (void*)runFrame);
            (void)client;
            return true;
        }

        // ---- applying ----

        int FirstFreeStickerSlot(const Attachments::Set& set,
                                 int limit = Attachments::STICKER_SLOTS)
        {
            for (int slot = 0; slot < limit; ++slot)
            {
                if (!set.stickers[slot].present || set.stickers[slot].kit <= 0)
                    return slot;
            }

            return -1;
        }

        const ArmoryInventory::ManagedItem* FindManaged(
            const std::vector<ArmoryInventory::ManagedItem>& items, uint64_t id)
        {
            for (const ArmoryInventory::ManagedItem& item : items)
            {
                if (item.id == id)
                    return &item;
            }

            return nullptr;
        }

        // The projected profile item is the last attachment state written for
        // this instance. Reading it back from the SOCache can come back empty for
        // an item that demonstrably carries attachments (the "[attach] ... did
        // not read back its saved attachments" lines), and rebuilding the set
        // from that empty base is what used to drop the charm when a sticker was
        // applied - and the stickers when a charm was applied, because
        // SyncAttachments clears every slot the set does not fill. Filling the
        // families the read missed from the profile keeps both on the weapon.
        void MergeProfileAttachments(
            Attachments::Set& set,
            const ArmoryInventory::ManagedItem* managed)
        {
            if (!managed)
                return;

            if (!set.charm.present)
                set.charm = managed->attachments.charm;

            for (int slot = 0; slot < Attachments::STICKER_SLOTS; ++slot)
            {
                if (!set.stickers[slot].present)
                    set.stickers[slot] = managed->attachments.stickers[slot];
            }
        }

        // A sticker or charm that was just used up: a second UseTool naming it
        // (a double click, the popup repeating) must not fall through to Valve
        // once the item is gone from the local inventory.
        struct ConsumedTool
        {
            uint64_t id = 0;
            uint64_t at = 0;
        };

        constexpr int MAX_CONSUMED = 8;
        constexpr uint64_t CONSUMED_WINDOW_MS = 30000;
        ConsumedTool g_consumed[MAX_CONSUMED]{};

        void RememberConsumed(uint64_t id)
        {
            const uint64_t now = NowMs();

            for (ConsumedTool& entry : g_consumed)
            {
                if (entry.id == 0 || now - entry.at > CONSUMED_WINDOW_MS)
                {
                    entry.id = id;
                    entry.at = now;
                    return;
                }
            }

            g_consumed[0].id = id;
            g_consumed[0].at = now;
        }

        bool RecentlyConsumed(uint64_t id)
        {
            const uint64_t now = NowMs();

            for (const ConsumedTool& entry : g_consumed)
            {
                if (entry.id == id && now - entry.at <= CONSUMED_WINDOW_MS)
                    return true;
            }

            return false;
        }

        // One apply, captured when the popup made it and carried out a moment
        // later on the main thread.
        struct Job
        {
            bool     charm = false;
            // A patch on an agent: same slot machinery as a sticker, three
            // slots instead of six, and no 3D placement.
            bool     patch = false;
            // A scrape or a take-off of an existing sticker (WearItemSticker)
            // instead of an apply.
            bool     scrape = false;
            int      slot = -1;
            int      wearPercent = 0;
            // A container opening: UseTool(key, case), or UseTool(case, case)
            // for a souvenir package and for a case opened without a key.
            bool     container = false;
            uint16_t containerDefinition = 0;
            uint64_t caseId = 0;
            uint64_t keyId = 0;
            char     caseInstanceId[128]{};
            char     keyInstanceId[128]{};
            uint64_t toolId = 0;
            uint64_t targetId = 0;
            int      kit = 0;
            int      seed = 0;
            int      slabSticker = 0;   // a Sticker Slab's sealed sticker, 0 = none
            int      position = -1;   // the popup's slot: where the sticker is drawn from
            char     toolInstanceId[128]{};
            bool     placed = false;
            float    wear = 0.0f;
            float    rotation = 0.0f;
            float    x = 0.0f;
            float    y = 0.0f;
            float    z = 0.0f;
            uint64_t dueMs = 0;
        };

        std::mutex g_jobsMutex;
        std::vector<Job> g_jobs;

        // A package whose object leaves the cache only once CS2's reveal page
        // has had it: the id, and the moment it may go.
        struct RevealRetire
        {
            uint64_t id = 0;
            uint64_t dueMs = 0;
        };

        std::vector<RevealRetire> g_revealRetires;

        // How long the object is kept. CS2's reveal runs a six-second timer that
        // is answered by the new found-in-crate item, so the page holds its
        // subject for that long - the same window the inventory cache gives the
        // drop before settling it (LootSOCache's CRATE_SETTLE_GRACE_MS).
        constexpr uint64_t REVEAL_RETIRE_MS = 10000;

        void QueueRevealRetire(uint64_t id)
        {
            if (!id)
                return;

            for (const RevealRetire& entry : g_revealRetires)
            {
                if (entry.id == id)
                    return;   // already waiting
            }

            g_revealRetires.push_back({ id, NowMs() + REVEAL_RETIRE_MS });
        }

        // Runs with the other queued work on the main thread: the object the
        // reveal page was waiting for leaves the cache once the page has had it.
        void RetireFinishedReveals()
        {
            if (g_revealRetires.empty())
                return;

            const uint64_t now = NowMs();
            int retired = 0;

            for (size_t index = 0; index < g_revealRetires.size();)
            {
                if (now < g_revealRetires[index].dueMs)
                {
                    ++index;
                    continue;
                }

                const uint64_t id = g_revealRetires[index].id;

                // destruct = false, as the immediate path does it: the object is
                // taken out of the cache and left alone, so a page that is still
                // open cannot be pulled out from under.
                if (LootSOCache::Remove(id, false))
                {
                    RememberConsumed(id);
                    ++retired;
                }

                g_revealRetires.erase(g_revealRetires.begin() +
                    static_cast<std::ptrdiff_t>(index));
            }

            if (retired)
                Log("[use-tool] %d opened package(s) left the grid after the reveal "
                    "page had them", retired);
        }

        // CS2's item schema is not readable from this side, so the definition
        // range the Bridge's schema dump gives agents (4613-5602) decides
        // whether a wear request is about a patch. Gloves overlap that range and
        // never carry a patch, so the overlap costs nothing.
        bool IsAgentDefinition(uint16_t definition)
        {
            return definition >= 4613 && definition <= 5602;
        }

        // CS2's scraping popup and its "take this sticker off" go through
        // InventoryAPI.WearItemSticker, which for our items would be sent to a
        // Game Coordinator that has never heard of them - the popup spins for
        // ever. Lootline answers the same native (unboxer.cpp OnWearSticker).
        bool QueueWearSticker(const char* itemIdText, int slot, int wear)
        {
            if (RuntimeModeState::Current() != RuntimeMode::Armory)
                return false;

            if (!itemIdText || !*itemIdText)
                return false;

            const uint64_t id = _strtoui64(itemIdText, nullptr, 10);

            if (!id || slot < 0 || slot >= Attachments::STICKER_SLOTS)
                return false;

            std::vector<ArmoryInventory::ManagedItem> items;
            if (!ArmoryInventory::SnapshotManagedItems(items))
                return false;

            const ArmoryInventory::ManagedItem* target = FindManaged(items, id);
            if (!target)
                return false;

            // The live item is what the popup is scraping; the projection is the
            // fallback for an item whose attributes CS2 cannot read back. Only a
            // slot neither of them fills is not a request this runtime answers.
            bool carries = target->attachments.stickers[slot].present &&
                target->attachments.stickers[slot].kit > 0;

            if (!carries)
            {
                Attachments::Set live;

                if (LootSOCache::ReadAttachments(id, live) ||
                    Attachments::ReadStickerSlotsViaItemView(id, live))
                    carries = live.stickers[slot].present && live.stickers[slot].kit > 0;
            }

            if (!carries)
            {
                Log("[use-tool] wear: slot %d of %016llX carries no sticker - forwarding",
                    slot, static_cast<unsigned long long>(id));
                return false;
            }

            Job job;
            job.scrape = true;
            job.targetId = id;
            job.slot = slot;
            job.wearPercent = wear;
            job.patch = IsAgentDefinition(target->definition);
            // A patch comes off whole: CS2's patch popup sends 0 for a removal.
            if (job.patch)
                job.wearPercent = 101;
            job.dueMs = NowMs() + APPLY_DELAY_MS;

            {
                std::lock_guard<std::mutex> lock(g_jobsMutex);
                for (const Job& pending : g_jobs)
                {
                    if (pending.scrape && pending.targetId == id && pending.slot == slot)
                        return true;   // a repeat of the same scrape
                }

                g_jobs.push_back(job);
            }

            Log("[use-tool] %s slot %d of %016llX: %s (wear %d) - answered locally",
                job.patch ? "patch" : "sticker", slot,
                static_cast<unsigned long long>(id),
                job.wearPercent > 100 ? "taking off" : "scraping", wear);
            return true;
        }

        bool ApplySticker(const Job& job)
        {
            // The target's own state is the base: an inconclusive read must never
            // replace what the weapon already carries.
            Attachments::Set current;
            const bool completeSnapshot = LootSOCache::ReadAttachments(job.targetId, current);

            // The exact managed Armory item for the target: its attachments are
            // what the profile says this instance carries.
            std::vector<ArmoryInventory::ManagedItem> managedItems;
            ArmoryInventory::SnapshotManagedItems(managedItems);
            const auto found = std::find_if(
                managedItems.begin(), managedItems.end(),
                [&job](const ArmoryInventory::ManagedItem& item)
                {
                    return item.id == job.targetId;
                });
            const ArmoryInventory::ManagedItem* managed =
                found != managedItems.end() ? &*found : nullptr;

            const bool profileCharmKnown = completeSnapshot || managed != nullptr;

            if (!completeSnapshot)
            {
                // CS2's ItemView getters expose sticker slots, but not the charm.
                // The managed Armory item supplies it below, so a sticker apply
                // never replaces the live charm with "none".
                if (!Attachments::ReadStickerSlotsViaItemView(job.targetId, current))
                {
                    Log("[use-tool] sticker %d: %016llX could not be read by SOCache or CS2 ItemView - not applying",
                        job.kit, static_cast<unsigned long long>(job.targetId));
                    return false;
                }

                Log("[use-tool] sticker target ItemView fallback; profile charm %s",
                    profileCharmKnown ? "recovered for exact item" : "unavailable");
            }

            Attachments::Set next = current;
            MergeProfileAttachments(next, managed);
            const int slots = job.patch ? PATCH_SLOTS : Attachments::STICKER_SLOTS;
            const int slot = FirstFreeStickerSlot(next, slots);

            if (slot < 0)
            {
                Log("[use-tool] %s %d: %016llX has no free slot (all %d taken)",
                    job.patch ? "patch" : "sticker", job.kit,
                    static_cast<unsigned long long>(job.targetId), slots);
                return false;
            }

            Attachments::StickerSlot& sticker = next.stickers[slot];
            sticker.present = true;
            sticker.kit = job.kit;
            sticker.scale = 1.0f;
            sticker.wear = !job.patch && job.wear > 0.0f ? (std::min)(job.wear, 1.0f) : 0.0f;
            sticker.rotation = !job.patch && job.placed ? job.rotation : 0.0f;
            sticker.offsetX = !job.patch && job.placed ? job.x : 0.0f;
            sticker.offsetY = !job.patch && job.placed ? job.y : 0.0f;
            // The gun position the sticker is drawn at: where the popup placed it,
            // which is not necessarily the slot it is kept in. A patch has no
            // placement: its slot is simply where it sits on the agent.
            if (!job.patch)
            {
                sticker.hasSchema = true;
                sticker.schema = job.position >= 0 ? job.position : slot;
            }

            bool written = false;
            if (completeSnapshot)
            {
                written = LootSOCache::SyncAttachments(job.targetId, next);
            }
            else
            {
                // Lootline's SyncStickers behavior: mutate sticker attributes in
                // place and leave an unreadable charm completely untouched.
                void* target = LootSOCache::Find(job.targetId);
                written = target && Attachments::WriteStickerSlots(target, next, &current);
                if (written)
                    Log("[use-tool] sticker-only write used: charm attributes preserved; full snapshot unavailable");
            }

            bool announced = false;
            if (written)
            {
                announced = LootSOCache::NotifyUpdated(job.targetId);
                // Verify the local inventory actually detached the consumed tool.
                const bool toolRemoved = LootSOCache::Remove(job.toolId, false);
                Log("[use-tool] consumed %s item %016llX removal=%s",
                    job.patch ? "patch" : "sticker",
                    static_cast<unsigned long long>(job.toolId), toolRemoved ? "SUCCESS" : "FAILED");

                if (toolRemoved)
                {
                    RememberConsumed(job.toolId);
                    // A stack is one item per unit: the unit the player used is
                    // gone, and the Armory lowers the count, so the last unit is
                    // the one that stops existing.
                    ArmoryInventory::RetireConsumedStackUnit(job.toolId);
                }

                // Persist only when every attachment family is known: either
                // from the live SOCache snapshot or from the exact managed profile
                // item merged with the ItemView sticker slots.
                if (profileCharmKnown)
                    Attachments::RecordApplied(
                        job.targetId, next, job.toolInstanceId, false, slot,
                        toolRemoved, job.patch);
                else
                    Log("[use-tool] sticker apply persisted later: charm state was not recoverable");
            }

            // A patch's popup is a different one from a sticker's: it waits for
            // "patch_apply" (1090), and a "sticker_apply" left it spinning for
            // ever on the agent screen.
            const bool notified = written &&
                DispatchCustomization(
                    job.patch ? NOTIFICATION_PATCH_APPLY : NOTIFICATION_STICKER_APPLY,
                    job.patch ? "patch_apply" : "sticker_apply",
                    job.targetId);

            Log("[use-tool] %s %d applied to %016llX in slot %d (position %d): "
                "attributes %s, inventory %s, popup %s, %s item %s",
                job.patch ? "patch" : "sticker", sticker.kit,
                static_cast<unsigned long long>(job.targetId), slot, sticker.schema,
                written ? "written" : "NOT written",
                announced ? "told" : "NOT told",
                notified ? "told" : "NOT told",
                job.patch ? "patch" : "sticker",
                written ? "used up" : "kept");
            return written;
        }

        // A scrape or a take-off of a sticker that is already on the item. The
        // popup's own wear value is the only thing that changes, so this writes
        // the slot and tells the inventory the way a Game Coordinator answer
        // would - and tells the popup when the sticker came off.
        bool ApplyWearSticker(const Job& job)
        {
            Attachments::Set current;
            const bool completeSnapshot = LootSOCache::ReadAttachments(job.targetId, current);

            if (!completeSnapshot &&
                !Attachments::ReadStickerSlotsViaItemView(job.targetId, current))
            {
                Log("[use-tool] wear: %016llX could not be read by SOCache or CS2 ItemView - not changing it",
                    static_cast<unsigned long long>(job.targetId));
                return false;
            }

            // The exact managed Armory item is what the profile says this
            // instance carries; an inconclusive read is filled from it, so a
            // scrape never rewrites the other slots from an empty base.
            std::vector<ArmoryInventory::ManagedItem> managedItems;
            ArmoryInventory::SnapshotManagedItems(managedItems);
            const auto found = std::find_if(
                managedItems.begin(), managedItems.end(),
                [&job](const ArmoryInventory::ManagedItem& item)
                {
                    return item.id == job.targetId;
                });

            Attachments::Set next = current;
            MergeProfileAttachments(next, found != managedItems.end() ? &*found : nullptr);

            if (job.slot < 0 || job.slot >= Attachments::STICKER_SLOTS ||
                !next.stickers[job.slot].present || next.stickers[job.slot].kit <= 0)
            {
                Log("[use-tool] wear: slot %d of %016llX is already empty",
                    job.slot, static_cast<unsigned long long>(job.targetId));
                return false;
            }

            const bool removed = job.wearPercent > 100;

            if (removed)
                next.stickers[job.slot] = Attachments::StickerSlot{};
            else
                next.stickers[job.slot].wear = (std::max)(
                    next.stickers[job.slot].wear,
                    (std::min)(1.0f, static_cast<float>(job.wearPercent) / 100.0f));

            bool written = false;
            if (completeSnapshot)
            {
                written = LootSOCache::SyncAttachments(job.targetId, next);
            }
            else
            {
                void* target = LootSOCache::Find(job.targetId);
                written = target && Attachments::WriteStickerSlots(target, next, &current);
            }

            if (!written)
            {
                Log("[use-tool] wear: slot %d of %016llX could not be written",
                    job.slot, static_cast<unsigned long long>(job.targetId));
                return false;
            }

            LootSOCache::NotifyUpdated(job.targetId);

            // The Bridge has to hear it too, or the next projection puts the
            // sticker back at its old wear.
            Attachments::RecordApplied(
                job.targetId, next, nullptr, false, job.slot, false, job.patch);

            // Lootline notifies only when the sticker comes off: a scrape is the
            // game's own wear change and the popup redraws itself.
            bool notified = false;
            if (removed)
            {
                notified = DispatchCustomization(
                    job.patch ? NOTIFICATION_PATCH_REMOVE : NOTIFICATION_STICKER_REMOVE,
                    job.patch ? "patch_remove" : "sticker_remove",
                    job.targetId);
            }

            Log("[use-tool] %s slot %d of %016llX %s (wear %d): attributes written, "
                "inventory told, %s",
                job.patch ? "patch" : "sticker", job.slot,
                static_cast<unsigned long long>(job.targetId),
                removed ? "taken off" : "scraped", job.wearPercent,
                removed ? (notified ? "popup told" : "popup NOT told")
                        : "the popup updates itself");
            return true;
        }

        bool ApplyCharm(const Job& job)
        {
            Attachments::Set current;
            const bool completeSnapshot = LootSOCache::ReadAttachments(job.targetId, current);
            if (!completeSnapshot)
            {
                // Preserve existing stickers when the full SOCache snapshot is unavailable.
                // CS2's ItemView getters provide the same sticker-slot fallback used by ApplySticker.
                if (!Attachments::ReadStickerSlotsViaItemView(job.targetId, current))
                {
                    Log("[use-tool] charm target stickers could not be read through SOCache or CS2 ItemView; refusing incomplete apply");
                    return false;
                }
                Log("[use-tool] charm target sticker slots read through CS2 ItemView fallback; preserving stickers");
            }

            // Same profile recovery as a sticker apply: stickers that are already
            // on the item but missing from the read would otherwise be cleared by
            // the write below.
            std::vector<ArmoryInventory::ManagedItem> managedItems;
            ArmoryInventory::SnapshotManagedItems(managedItems);
            const auto found = std::find_if(
                managedItems.begin(), managedItems.end(),
                [&job](const ArmoryInventory::ManagedItem& item)
                {
                    return item.id == job.targetId;
                });

            Attachments::Set next = current;
            MergeProfileAttachments(next, found != managedItems.end() ? &*found : nullptr);
            Attachments::Charm& charm = next.charm;
            charm.present = true;
            charm.kit = job.kit;
            charm.seed = job.seed;
            charm.x = job.placed ? job.x : 0.0f;
            charm.y = job.placed ? job.y : 0.0f;
            charm.z = job.placed ? job.z : 0.0f;

            // Lootline writes these fields on every charm apply; zero clears any old
            // Sticker Slab sticker or highlight clip when a charm is replaced. A slab
            // is drawn from the sticker sealed inside it, so its own sticker has to
            // be written here - writing 0 leaves the slab an empty frame on the gun.
            charm.hasSticker = true;
            charm.sticker = job.slabSticker > 0 ? job.slabSticker : 0;
            charm.hasHighlight = true;
            charm.highlight = 0;

            const bool written = LootSOCache::SyncAttachments(job.targetId, next);
            bool announced = false;

            if (written)
            {
                announced = LootSOCache::NotifyUpdated(job.targetId);
                // Verify the local inventory actually detached the consumed tool.
                const bool toolRemoved = LootSOCache::Remove(job.toolId, false);
                Log("[use-tool] consumed charm item %016llX removal=%s",
                    static_cast<unsigned long long>(job.toolId), toolRemoved ? "SUCCESS" : "FAILED");
                if (toolRemoved)
                {
                    RememberConsumed(job.toolId);
                    // The charm item is gone from the grid now, but the instance
                    // stays in the profile, so the next projection makes it
                    // again until the Bridge has merged the applied charm (and
                    // the retire then leaves it out). That re-creation must be
                    // silent: a charm added this session was badged new, and
                    // without this record CS2 showed it as a new item again
                    // right after it went onto the weapon.
                    ArmoryInventory::MarkDelivered(job.toolId);
                }
                // A charm is not spent by hanging it on a weapon: CS2 gives it
                // back when it is detached, and so does Lootline (unboxer.cpp
                // FinishCharmJobs creates the charm item again rather than
                // deleting it). The instance therefore stays in the Armory
                // profile - no consumedToolInstanceId - while its object leaves
                // the inventory grid; taking it off makes the object again.
                Attachments::RecordApplied(
                    job.targetId, next, nullptr, true, -1, false);
            }

            const bool notified = written &&
                DispatchCustomization(NOTIFICATION_KEYCHAIN_APPLY, "keychain_apply", job.targetId);

            Log("[use-tool] charm %d (seed %d) hung on %016llX at x %.3f y %.3f z %.3f (%s): "
                "attributes %s, inventory %s, popup %s, charm item %s",
                charm.kit, charm.seed, static_cast<unsigned long long>(job.targetId),
                charm.x, charm.y, charm.z,
                job.placed ? "the popup's spot" : "no placement - the usual spot",
                written ? "written" : "NOT written",
                announced ? "told" : "NOT told",
                notified ? "told" : "NOT told",
                written ? "used up" : "kept");
            return written;
        }

        // Wall-clock milliseconds, unlike NowMs() (steady_clock's time since
        // boot). A drop's id carries this value above bit 12 and the Armory
        // profile keeps the same moment as the item's creation date, so it has
        // to be the real date: a boot-relative number gave the drop an id below
        // every Armory item's (0x7000000B.. against 0x701A..), which CS2's
        // id-ordered grid drew at the bottom of the group, and recorded it as
        // 1970-01-01, which made the next projection create it a second time.
        uint64_t EpochMs()
        {
            FILETIME fileTime{};
            GetSystemTimeAsFileTime(&fileTime);

            ULARGE_INTEGER ticks;
            ticks.LowPart = fileTime.dwLowDateTime;
            ticks.HighPart = fileTime.dwHighDateTime;

            // 100-ns ticks since 1601-01-01 to milliseconds since 1970-01-01.
            return (ticks.QuadPart - 116444736000000000ull) / 10000ull;
        }

        // Kept free of local objects so it may sit inside __try.
        // Unix seconds as an ISO date, for the report the Bridge reads.
        std::string IsoTimeSeconds(uint64_t seconds)
        {
            const std::time_t value = static_cast<std::time_t>(seconds);
            std::tm utc{};
            if (gmtime_s(&utc, &value) != 0) return std::string{};

            char text[32]{};
            std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec);
            return text;
        }

        // Opens one of the Armory's cases the way the Game Coordinator would.
        //
        // CS2's Unlock button sends InventoryAPI.UseTool(key, case) and starts the
        // reel immediately; the answer it waits for never comes for an item Valve
        // does not know. So the runtime rolls from the container's table, makes
        // the drop in the local inventory as a found-in-crate item, takes the case
        // and the key, and sends the "crate_unlock" notification the popup
        // listens for. The drop is reported to the Bridge, which writes it into
        // the Armory profile under the same instance id - so the next Apply keeps
        // it instead of putting the case back.
        bool ApplyContainer(const Job& job)
        {
            Containers::Rolled rolled;
            if (!Containers::Roll(job.containerDefinition, rolled))
            {
                Log("[use-tool] case %016llX: definition %u has no drop table - not opening",
                    static_cast<unsigned long long>(job.caseId), job.containerDefinition);
                return false;
            }

            // Whole seconds, because the Bridge stores the ISO date this report
            // carries and projects the item back from it: a millisecond part
            // here would not survive the round trip, and the re-projection would
            // derive a different id for the same drop - two of it on the grid.
            const uint64_t createdAtMs = EpochMs() / 1000ull * 1000ull;
            char dropInstanceId[96]{};
            std::snprintf(dropInstanceId, sizeof(dropInstanceId), "case-drop-%llu",
                static_cast<unsigned long long>(createdAtMs));

            // The same quality the Armory's projection will give this instance.
            const int quality = rolled.souvenir ? 12 : rolled.statTrak ? 9 :
                rolled.definition >= 500 ? 3 : 4;
            const int statTrak = rolled.statTrak ? 0 : -1;

            LootSOCache::NewItem drop;
            drop.definition = rolled.definition;
            drop.paintKit = rolled.paintKit;
            drop.quality = quality;
            drop.rarity = rolled.rarity;
            drop.seed = rolled.seed;
            drop.wear = rolled.wear;
            drop.statTrak = statTrak;
            drop.tradableAfter = static_cast<uint32_t>(std::time(nullptr) + 7 * 24 * 60 * 60);
            // A drop arrives NEW with the pickup method the Game Coordinator
            // sends for an opening (found in crate, 5). CS2's weapon-case popup
            // cancels its "unable to retrieve your item" timer only for such an
            // update - with PICKUP_PURCHASED the reel always ended in that
            // error (Lootline unboxer.cpp:383).
            drop.pickup = LootSOCache::PICKUP_FOUND_IN_CRATE;
            drop.origin = ORIGIN_FOUND_IN_CRATE;
            drop.id = ArmoryInventory::ProjectedItemId(dropInstanceId, rolled.definition, quality,
                rolled.rarity, rolled.paintKit, rolled.seed, rolled.wear, statTrak, createdAtMs);

            const LootSOCache::CreateResult created = LootSOCache::Create(drop);
            if (created != LootSOCache::CreateResult::Ok)
            {
                Log("[use-tool] case %016llX: the drop (def %u paint %d) could not be created (%d) - case and key kept",
                    static_cast<unsigned long long>(job.caseId), rolled.definition, rolled.paintKit,
                    static_cast<int>(created));
                return false;
            }

            // A package opened as its own tool (no separate key): CS2's reveal
            // page binds to the item the tool acted on, and here that item is the
            // package itself. Taking it out of the cache while the page is still
            // open is what left the page with nothing to draw - the black reveal
            // the player sees until they close it, after which the skin is in
            // the grid because that is the drop, already created above. Keeping
            // the package object for the length of the reveal and retiring it
            // after is the whole fix. A keyed case is a different item from its
            // drop, so it leaves straight away, as before.
            const bool selfTool = job.keyId == 0;

            bool caseRemoved = false;

            if (selfTool)
                QueueRevealRetire(job.caseId);
            else
                caseRemoved = LootSOCache::Remove(job.caseId, false);

            const bool keyRemoved = job.keyId == 0 || LootSOCache::Remove(job.keyId, false);
            // The drop has now been given to CS2: record it as delivered the moment
            // it is created, not only at the next adoption. The Bridge writes it
            // into the profile afterwards, and the projection that follows would
            // otherwise see an unknown id and badge the item the player has already
            // unboxed as new again; in the next session it must read as an item
            // that was always in the profile.
            ArmoryInventory::MarkDelivered(drop.id);

            if (caseRemoved) RememberConsumed(job.caseId);
            if (job.keyId && keyRemoved) RememberConsumed(job.keyId);

            const bool notified = DispatchCustomization(NOTIFICATION_UNLOCK_CRATE, "crate_unlock", drop.id);

            Attachments::ContainerOpen report;
            report.caseInstanceId = job.caseInstanceId;
            report.keyInstanceId = job.keyInstanceId;
            report.dropInstanceId = dropInstanceId;
            report.definition = rolled.definition;
            report.paintKit = rolled.paintKit;
            report.rarity = rolled.rarity;
            report.quality = quality;
            report.seed = rolled.seed;
            report.wear = rolled.wear;
            report.statTrak = rolled.statTrak;
            report.souvenir = rolled.souvenir;
            report.createdAt = IsoTimeSeconds(createdAtMs / 1000);
            report.tradableAfter = IsoTimeSeconds(drop.tradableAfter);
            Attachments::RecordContainerOpen(report);

            Log("[use-tool] case %u (%016llX) opened with key %016llX: def %u paint %d rarity %d float %.5f "
                "seed %d%s%s -> drop %016llX, case %s, key %s, popup %s",
                job.containerDefinition, static_cast<unsigned long long>(job.caseId),
                static_cast<unsigned long long>(job.keyId), rolled.definition, rolled.paintKit,
                rolled.rarity, rolled.wear, rolled.seed,
                rolled.statTrak ? " StatTrak" : "", rolled.souvenir ? " Souvenir" : "",
                static_cast<unsigned long long>(drop.id),
                selfTool ? "kept for the reveal" : (caseRemoved ? "used up" : "NOT removed"), keyRemoved ? "used up" : "NOT removed",
                notified ? "told" : "NOT told");
            return true;
        }

        void RunJob(const Job& job)
        {
            __try
            {
                if (job.container)
                    ApplyContainer(job);
                else if (job.scrape)
                    ApplyWearSticker(job);
                else if (job.charm)
                    ApplyCharm(job);
                else
                    ApplySticker(job);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                Log("[use-tool] exception while applying - the item was left as it was");
            }
        }

        void ProcessJobs()
        {
            if (g_inJobs.exchange(true))
                return;

            std::vector<Job> due;
            const uint64_t now = NowMs();

            {
                std::lock_guard<std::mutex> lock(g_jobsMutex);

                for (auto it = g_jobs.begin(); it != g_jobs.end();)
                {
                    if (now >= it->dueMs)
                    {
                        due.push_back(*it);
                        it = g_jobs.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }

            for (const Job& job : due)
                RunJob(job);

            RetireFinishedReveals();

            g_inJobs.store(false);
        }

        // True = handled locally, never sent to Valve. False = not ours, the
        // game's own path runs unchanged.
        bool QueueUseTool(const char* toolIdText, const char* itemIdText)
        {
            if (RuntimeModeState::Current() != RuntimeMode::Armory)
                return false;

            // CS2 sends the subject as the TARGET and a tool id as the tool,
            // except when the item is its own tool: a souvenir package opened
            // from the Armory arrives as UseTool("undefined", packageId) - the
            // text is not a number at all, which the game's own path then hands
            // to the Game Coordinator, and that answers with the Steam
            // connection error because it has never heard of the package.
            uint64_t toolId = toolIdText && *toolIdText
                ? _strtoui64(toolIdText, nullptr, 10)
                : 0;

            const uint64_t namedTarget = itemIdText && *itemIdText
                ? _strtoui64(itemIdText, nullptr, 10)
                : 0;

            if (!toolId && namedTarget)
                toolId = namedTarget;

            if (!toolId)
                return false;

            // Tools that are USED rather than applied (the Charm Detachment
            // Pack hands CS2 three detachments) come before the sticker/charm
            // checks: Lootline handles them in the same UseTool hook,
            // unboxer.cpp FinishToolJobs.
            if (Tools::HandleUseTool(toolId))
            {
                Log("[use-tool] tool %llu handled by the tools module",
                    static_cast<unsigned long long>(toolId));
                return true;
            }

            // A request with no target id at all names the tool as its own
            // subject: Lootline takes the Charm Detachment Pack as
            // `UseTool(tool, "")` and a souvenir package as `UseTool(case, "")`
            // (unboxer.cpp:6731). Both are read as UseTool(item, item), so a
            // package opened that way reaches the container branch below
            // instead of being sent to a Game Coordinator that refuses it.
            const uint64_t targetId = itemIdText && *itemIdText
                ? _strtoui64(itemIdText, nullptr, 10)
                : toolId;

            if (!targetId)
                return false;

            // A container: CS2's Unlock button calls UseTool(key, case), and a
            // souvenir package (or a case opened without a key) calls
            // UseTool(case, case) or UseTool(case, ""). The Game Coordinator has never heard of an
            // Armory case, so the opening is answered here - forwarded, the reel
            // would spin for ever.
            {
                std::vector<ArmoryInventory::ManagedItem> owned;
                if (ArmoryInventory::SnapshotManagedItems(owned))
                {
                    const ArmoryInventory::ManagedItem* caseItem = FindManaged(owned, targetId);
                    Containers::Entry container;

                    if (caseItem && Containers::Find(caseItem->definition, container))
                    {
                        if (RecentlyConsumed(targetId))
                        {
                            Log("[use-tool] case %016llX was just opened - the repeat is answered locally",
                                static_cast<unsigned long long>(targetId));
                            return true;
                        }

                        // A key that is not one of ours cannot be spent here; the
                        // case still opens, and only its own key is taken.
                        const ArmoryInventory::ManagedItem* keyItem =
                            toolId != targetId ? FindManaged(owned, toolId) : nullptr;

                        Job job;
                        job.container = true;
                        job.caseId = targetId;
                        job.keyId = keyItem ? toolId : 0;
                        job.containerDefinition = caseItem->definition;
                        strncpy_s(job.caseInstanceId, sizeof(job.caseInstanceId),
                            caseItem->instanceId.c_str(), _TRUNCATE);
                        if (keyItem)
                            strncpy_s(job.keyInstanceId, sizeof(job.keyInstanceId),
                                keyItem->instanceId.c_str(), _TRUNCATE);
                        job.dueMs = NowMs() + OPEN_RESULT_DELAY_MS;

                        {
                            std::lock_guard<std::mutex> lock(g_jobsMutex);
                            for (const Job& pending : g_jobs)
                            {
                                if (pending.container && pending.caseId == job.caseId)
                                    return true;   // a double click
                            }

                            g_jobs.push_back(job);
                        }

                        Log("[use-tool] case %016llX (%s): opening locally with key %016llX",
                            static_cast<unsigned long long>(job.caseId), container.name.c_str(),
                            static_cast<unsigned long long>(job.keyId));
                        return true;
                    }

                    if (caseItem)
                    {
                        // Ours, but with no drop table for its definition, so it
                        // cannot open here and falls through to CS2, whose Game
                        // Coordinator has never heard of it. Name the definition
                        // instead of letting the item look like a case.
                        Log("[use-tool] %016llX def=%u has no container table - forwarding to CS2",
                            static_cast<unsigned long long>(targetId), caseItem->definition);
                    }
                }
            }

            if (toolId == targetId)
                return false;

            if (RecentlyConsumed(toolId))
            {
                Log("[use-tool] %llu was just used up - the repeat is answered locally",
                    static_cast<unsigned long long>(toolId));
                return true;
            }

            std::vector<ArmoryInventory::ManagedItem> items;
            if (!ArmoryInventory::SnapshotManagedItems(items))
                return false;

            const ArmoryInventory::ManagedItem* tool = FindManaged(items, toolId);
            const ArmoryInventory::ManagedItem* target = FindManaged(items, targetId);

            // Exact item identity on both sides: a sticker or charm the player
            // owns for real is Valve's, and a target that isn't an Armory item
            // is not ours to change.
            if (!tool || !target)
                return false;

            if (tool->definition != DEF_STICKER && tool->definition != DEF_KEYCHAIN &&
                tool->definition != DEF_PATCH)
                return false;

            const bool charm = tool->definition == DEF_KEYCHAIN;
            // A patch tool used on an agent: CS2's own flow waits for the Game
            // Coordinator to write the patch, so forwarded it spins for ever
            // and the agent never gets it. Handled here like a sticker.
            const bool patch = tool->definition == DEF_PATCH;

            // The Armory projection stores a sticker/charm tool's kit identity
            // in its native tool fields (stickerKit / keychain / keychainSeed).
            // Attachments::Read is for attachments already applied to a weapon;
            // reading the tool as an attachment-bearing weapon always misses.
            Job job;
            job.charm = charm;
            job.patch = patch;
            job.toolId = toolId;
            job.targetId = targetId;
            strncpy_s(job.toolInstanceId, sizeof(job.toolInstanceId),
                tool->instanceId.c_str(), _TRUNCATE);
            job.dueMs = NowMs() + APPLY_DELAY_MS;

            if (charm)
            {
                if (tool->keychain <= 0)
                {
                    Log("[use-tool] charm tool %016llX has no projected keychain kit (keychain=%d) - forwarding",
                        static_cast<unsigned long long>(toolId), tool->keychain);
                    return false;
                }

                job.kit = tool->keychain;
                job.seed = tool->keychainSeed;
                job.slabSticker = tool->keychainSticker;

                PlacementValues placement;
                job.placed = ReadKeychainPlacement(placement);
                job.x = placement.offsetX;
                job.y = placement.offsetY;
                job.z = placement.offsetZ;

                if (job.slabSticker > 0)
                    Log("[use-tool] slab charm %d seals sticker %d",
                        job.kit, job.slabSticker);

                Log("[use-tool] charm %d on %016llX: %s - applying",
                    job.kit, static_cast<unsigned long long>(targetId),
                    job.placed
                        ? "at the popup's spot"
                        : "the popup's spot could not be read - the usual spot");
            }
            else
            {
                if (tool->stickerKit <= 0)
                {
                    Log("[use-tool] %s tool %016llX has no projected %s kit (stickerKit=%d) - forwarding",
                        patch ? "patch" : "sticker",
                        static_cast<unsigned long long>(toolId),
                        patch ? "patch" : "sticker", tool->stickerKit);
                    return false;
                }

                job.kit = tool->stickerKit;
                job.wear = tool->wear;

                if (patch)
                {
                    // A patch has no 3D placement: it simply sits in one of the
                    // agent's three slots. Which slot the popup picked lives in a
                    // global Lootline reads through its own signature, which this
                    // build does not carry - so the first free slot it is.
                    Log("[use-tool] patch %d on %016llX: first free slot - applying",
                        job.kit, static_cast<unsigned long long>(targetId));
                }
                else
                {
                    int popupSlot = -1;
                    PlacementValues placement;
                    job.placed = ReadStickerPlacement(popupSlot, placement);
                    job.wear = placement.wear;
                    job.rotation = placement.rotation;
                    job.x = placement.offsetX;
                    job.y = placement.offsetY;

                    if (job.placed && popupSlot >= 0 && popupSlot < Attachments::STICKER_SLOTS)
                        job.position = popupSlot;

                    Log("[use-tool] sticker %d on %016llX: %s - applying",
                        job.kit, static_cast<unsigned long long>(targetId),
                        job.placed
                            ? "at the popup's spot"
                            : "the popup's placement could not be read - first free slot, default position");
                }
            }

            {
                std::lock_guard<std::mutex> lock(g_jobsMutex);

                for (const Job& pending : g_jobs)
                {
                    if (pending.toolId == job.toolId && pending.targetId == job.targetId)
                        return true;   // already applying (a double click)
                }

                g_jobs.push_back(job);
            }

            return true;
        }

        void __fastcall HkUseTool(void* api, const char* toolId, const char* itemId)
        {
            // Log at the actual detour boundary, before any Armory/mode/identity
            // filters. Previously every diagnostic was downstream of those
            // filters, so zero [use-tool] lines could not distinguish a dead
            // hook from a live hook forwarding an ordinary CS2 request.
            const uint64_t call = g_hookCalls.fetch_add(1) + 1;
            const bool trace = call <= 32 || (call % 128) == 0;
            if (trace)
            {
                Log("[use-tool] hook-entry #%llu mode=%d api=%p toolArg=%p(\"%.40s\") "
                    "targetArg=%p(\"%.40s\") original=%p",
                    static_cast<unsigned long long>(call),
                    static_cast<int>(RuntimeModeState::Current()),
                    api, toolId, toolId ? toolId : "",
                    itemId, itemId ? itemId : "",
                    reinterpret_cast<void*>(g_originalUseTool));
            }

            if (g_inHook.exchange(true))
            {
                if (trace)
                    Log("[use-tool] hook-entry #%llu reentrant - forwarding to original",
                        static_cast<unsigned long long>(call));
                if (g_originalUseTool)
                    g_originalUseTool(api, toolId, itemId);
                return;
            }

            bool handled = false;

            __try
            {
                handled = QueueUseTool(toolId, itemId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                Log("[use-tool] hook-entry #%llu exception while reading request - forwarding",
                    static_cast<unsigned long long>(call));
                handled = false;
            }

            g_inHook.store(false);

            if (trace)
                Log("[use-tool] hook-entry #%llu decision=%s",
                    static_cast<unsigned long long>(call),
                    handled ? "handled locally" : "forwarded to CS2");

            if (handled)
                return;

            if (g_originalUseTool)
                g_originalUseTool(api, toolId, itemId);
        }

        // CS2's scrape / take-off. Answered locally for an Armory item that
        // carries a sticker in that slot; everything else is the game's own.
        bool __fastcall HkWearItemSticker(void* api, const char* itemId, int slot, int wear)
        {
            bool handled = false;

            __try
            {
                handled = QueueWearSticker(itemId, slot, wear);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                handled = false;
            }

            if (handled)
                return true;

            return g_originalWearSticker ? g_originalWearSticker(api, itemId, slot, wear) : false;
        }
    }

    bool Ready()
    {
        return g_installed.load();
    }

    void SetLoadoutQuiet(bool quiet)
    {
        const bool previous = g_loadoutQuiet.exchange(quiet);

        if (previous == quiet)
            return;

        Log("[use-tool] queued applies %s",
            quiet ? "held until the pawn is back" : "resume");
    }

    const char* LastError()
    {
        return g_lastError;
    }

    bool Initialize()
    {
        // The drop tables a container opening rolls from (the Bridge writes
        // them next to the inventory projection).
        Containers::Initialize();

        if (g_installed.load())
            return true;

        g_attempts += 1;
        Log("[use-tool] initialize attempt=%d installed=%d mode=%d",
            g_attempts, g_installed.load() ? 1 : 0,
            static_cast<int>(RuntimeModeState::Current()));

        if (!MH_CreateHook_p || !MH_EnableHook_p)
        {
            std::snprintf(g_lastError, sizeof(g_lastError), "MinHook unavailable");
            Log("[use-tool] %s", g_lastError);
            return false;
        }

        const ModuleInfo client = GetClientModule();
        if (!client.valid())
        {
            std::snprintf(g_lastError, sizeof(g_lastError), "client.dll unavailable");
            Log("[use-tool] %s", g_lastError);
            return false;
        }

        // Every apply needs what the popup placed; resolve it first so the log
        // says up front whether CS2's own placement survived a game update.
        ResolvePlacement(client);

        // The same function Lootline hooks: the client's UseTool, found by its
        // signature (the one LootSchema already resolves the inventory offset
        // from). The script registration is the fallback if it ever moves.
        const char* source = "signature";
        uintptr_t function = ScanPattern(client, LootPatterns::UseTool);

        if (!function)
        {
            function = ResolveScriptFunction(client, "UseTool");
            source = "InventoryAPI registration";
        }

        if (!function)
        {
            std::snprintf(g_lastError, sizeof(g_lastError), "UseTool not found (signature and API name)");
            Log("[use-tool] %s", g_lastError);
            return false;
        }

        if (MH_CreateHook_p(reinterpret_cast<void*>(function),
            reinterpret_cast<void*>(&HkUseTool),
            reinterpret_cast<void**>(&g_originalUseTool)) != 0)
        {
            std::snprintf(g_lastError, sizeof(g_lastError), "MH_CreateHook(UseTool) failed");
            Log("[use-tool] %s", g_lastError);
            return false;
        }

        if (MH_EnableHook_p(reinterpret_cast<void*>(function)) != 0)
        {
            std::snprintf(g_lastError, sizeof(g_lastError), "MH_EnableHook(UseTool) failed");
            Log("[use-tool] %s", g_lastError);
            return false;
        }

        // The scraping popup and "take the sticker off": the same native
        // Lootline hooks (hooks.cpp hkWearItemSticker). Missing here only means
        // those requests keep going to the game, so it is not fatal.
        {
            const uintptr_t wearSticker = ResolveInventoryFunction("WearItemSticker");

            if (!wearSticker)
            {
                Log("[use-tool] WearItemSticker not found in this build - scraping and take-off stay with CS2");
            }
            else if (MH_CreateHook_p(reinterpret_cast<void*>(wearSticker),
                         reinterpret_cast<void*>(&HkWearItemSticker),
                         reinterpret_cast<void**>(&g_originalWearSticker)) == 0 &&
                     MH_EnableHook_p(reinterpret_cast<void*>(wearSticker)) == 0)
            {
                Log("[use-tool] sticker wear hook: ok at 0x%p (scraping and take-off answered locally)",
                    (void*)wearSticker);
            }
            else
            {
                Log("[use-tool] sticker wear hook could not be installed - scraping stays with CS2");
            }
        }

        const bool notifier = ResolveNotifier(client);

        g_installed.store(true);
        g_lastError[0] = '\0';

        Log("[use-tool] hook: ok at 0x%p via %s (CS2's inventory applies Armory stickers and charms)",
            (void*)function, source);
        Log("[use-tool] placement pointers: sticker slot=%p x=%p y=%p rotation=%p wear=%p; charm x=%p y=%p z=%p",
            static_cast<const void*>(g_stickerSlot), static_cast<const void*>(g_stickerOffsetX),
            static_cast<const void*>(g_stickerOffsetY), static_cast<const void*>(g_stickerRotation),
            static_cast<const void*>(g_stickerWear), static_cast<const void*>(g_keychainOffsetX),
            static_cast<const void*>(g_keychainOffsetY), static_cast<const void*>(g_keychainOffsetZ));
        Log("[use-tool] placement: sticker %s, charm %s",
            (g_stickerSlot && g_stickerOffsetX && g_stickerOffsetY && g_stickerRotation && g_stickerWear)
                ? "ok" : "NOT found - first free slot, default position",
            (g_keychainOffsetX && g_keychainOffsetY && g_keychainOffsetZ)
                ? "ok" : "NOT found - the usual spot");
        Log("[use-tool] popup notification: %s", notifier
            ? "ok (the applying spinner finishes)"
            : "NOT found - the item changes, the popup is not told");

        return true;
    }

    void Tick()
    {
        if (!g_installed.load())
        {
            if (g_attempts >= MAX_ATTEMPTS)
                return;

            const uint64_t now = NowMs();
            const uint64_t previous = g_lastAttemptMs.load();

            if (previous != 0 && now - previous < RETRY_INTERVAL_MS)
                return;

            g_lastAttemptMs.store(now);
            Initialize();
        }

        if (!g_installed.load())
            return;

        const ModuleInfo client = GetClientModule();
        if (client.valid())
            TryInstallRunFrame(client);

        // Without panorama's frame hook the item still changes, but the popup's
        // event would be sent from a thread panorama drops it on. FrameStageNotify
        // is only this stand-in - and it is still an apply, so it honours the same
        // death gate the frame hook does.
        if (!g_runFrameHooked.load() && !g_loadoutQuiet.load())
            ProcessJobs();
    }

    uintptr_t ResolveInventoryFunction(const char* name)
    {
        if (!name || !*name)
            return 0;

        const ModuleInfo client = GetClientModule();
        if (!client.valid())
            return 0;

        const uintptr_t strict = ResolveScriptFunction(client, name);
        if (strict)
            return strict;

        return ResolveScriptFunctionLoose(client, name);
    }

    bool NotifyCustomization(int type, const char* typeName, uint64_t itemId)
    {
        return DispatchCustomization(type, typeName, itemId);
    }
}

namespace NativeApply
{
    bool RunFrameHooked()
    {
        return RunFrameHookedImpl();
    }
}
