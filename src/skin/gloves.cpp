#include "skin/gloves.h"

#include "config/offsets.h"
#include "diagnostics/log.h"
#include "inventory/loadout.h"
#include "inventory/armory_inventory.h"
#include "inventory/runtime_mode.h"
#include "memory/access.h"
#include "sdk/entities.h"
#include "sdk/functions.h"
#include "sdk/handles.h"
#include "sdk/item_view.h"
#include "skin/glove_attribute_manager.h"
#include "skin/glove_model_refresh.h"
#include "skin/glove_paintkit_schema.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

namespace
{
    constexpr std::uint16_t DEFAULT_T_GLOVES = 5028;
    constexpr std::uint16_t DEFAULT_CT_GLOVES = 5029;
    constexpr int APPLY_FRAMES = 4;
    constexpr int CLEAR_FRAMES = 2;
    constexpr std::uint64_t FOLLOW_UP_DELAYS_MS[] = { 400, 1200, 3000 };
    constexpr std::uint64_t VERIFY_INTERVAL_MS = 1000;

    // A rebuilt model is looked for on a slower cadence than the attribute
    // heartbeat: reading the model name walks the scene node and pulls a string.
    constexpr std::uint64_t MODEL_VERIFY_INTERVAL_MS = 1500;

    // How long a rebuild the agent / refresh paths reported is still worth acting on.
    constexpr std::uint64_t MODEL_REBUILD_GRACE_MS = 2500;

    // Frames the game gets to consume m_bNeedToReApplyGloves after we raise it.
    constexpr std::uint64_t FLAG_CONSUME_GRACE_FRAMES = 4;

    // A raise of m_bNeedToReApplyGloves this soon after our own write is still
    // ours. Anything later is the game asking for a rebuild on its own, which is
    // the signal the proven changer treats as "the gloves were reset".
    constexpr std::uint64_t OWN_FLAG_FRAMES = 3;

    // Selling a defuse kit leaves the gloves CS2 draws on its rebuilt model on
    // the skeleton, and re-applying alone does not put ours back - the player
    // model has to be swapped for one frame so the game raises the reapply flag
    // itself. The swap is asked for this long after the sale.
    constexpr std::uint64_t KIT_SOLD_REFRESH_DELAY_MS = 200;

    bool g_appliedCustomGloves = false;
    bool g_appliedThisTick = false;

    std::uintptr_t g_lastPawn = 0;
    std::uint16_t g_lastDefinition = 0;
    int g_lastPaintKit = -1;
    int g_lastSeed = -1;
    float g_lastWear = -1.0f;
    float g_lastSpawnTime = -1.0f;
    std::uint8_t g_lastTeam = 0xFF;

    int g_updateFrames = 0;
    int g_clearFrames = 0;
    std::uint64_t g_frame = 0;
    float g_followUpSpawnTime = -1.0f;
    std::uint64_t g_spawnSeenAt = 0;
    std::size_t g_followUpIndex = 0;
    std::uint64_t g_lastVerifyMs = 0;

    // m_bNeedToReApplyGloves ownership. The byte belongs to us the moment we
    // write it; only the game clearing it can make the next raise a reset of
    // ours to answer.
    bool g_flagIsOurs = false;
    std::uint64_t g_flagClearFrame = 0;

    // Frame of the last write we made to the glove item (apply or clear). A raise
    // more than OWN_FLAG_FRAMES later is the game's, not ours.
    std::uint64_t g_lastWriteFrame = 0;

    // Defuse kit bought / sold. A new spawn starts over, because dying with a kit
    // is not selling it.
    bool g_haveDefuserState = false;
    bool g_lastHasDefuser = false;
    std::uint64_t g_kitRefreshAt = 0;
    std::uintptr_t g_kitSoldPawn = 0;

    // The pawn's model name. A rebuild - the agent swap, the stage-6 refresh
    // swap, CS2's own round start - puts its own gloves back on the skeleton
    // while every field the reset checks read still looks applied.
    std::uintptr_t g_modelNamePawn = 0;
    std::string g_modelName;
    std::uint64_t g_lastModelCheckMs = 0;

    // Set by NotifyGloveModelRebuild() for a pawn whose model we know changed.
    std::uintptr_t g_rebuildPawn = 0;
    std::uint64_t g_rebuildAtMs = 0;

    // Spawn-time guard. On this build the field can hold a nonsense value (the
    // log showed 1.4e34) or a number that climbs every frame. Treating either as
    // "respawning" re-armed APPLY_FRAMES on every frame, so every weapon model
    // was rebuilt continuously - the stutter, the flickering stickers and the
    // second charm hanging on the gun all come from that loop.
    bool g_spawnTimeTrusted = true;

    // Moves seen on the current pawn. A pawn keeps one spawn time for its whole
    // life, so more than two moves means the field is not a spawn time.
    std::uintptr_t g_spawnMovePawn = 0;
    int g_spawnMovesForPawn = 0;

    // Last gloves actually written, for GloveIdentityChangedThisTick().
    std::uint16_t g_appliedDefinition = 0;
    std::uint8_t g_appliedTeam = 0xFF;
    bool g_identityChanged = false;

    // Once-per-change log de-duplication. Hoisted out of their functions so a
    // pawn reset can clear them: left standing they silence the first report of
    // every later match, which is exactly when a regression has to be seen.
    int g_lastArmoryLogMatch = -1;
    std::uint8_t g_lastArmoryLogTeam = 0xFF;
    std::uint16_t g_lastArmoryLogDefinition = 0;
    int g_lastReportedKit = -1;
    std::uint64_t g_lastRebuildLogMs = 0;
    bool g_rebuildFlagReported = false;
    std::uint8_t g_lastUnresolvedTeam = 0xFF;

    // 0 = dead, 1 = alive, 0xFF = not known yet. Death -> alive is the respawn
    // signal this build can trust; the spawn-time field cannot provide it.
    std::uint8_t g_lastHealth = 0xFF;

    std::uint16_t DefaultDefinition(std::uint8_t team)
    {
        if (team == 2) return DEFAULT_T_GLOVES;
        if (team == 3) return DEFAULT_CT_GLOVES;
        return 0;
    }

    bool IsDefaultDefinition(std::uint16_t definition)
    {
        return definition == DEFAULT_T_GLOVES || definition == DEFAULT_CT_GLOVES;
    }

    bool IsGloveSlot(const std::string& slot)
    {
        return slot == "glove" || slot == "gloves";
    }

    // True when the glove view no longer carries the paint kit it was given. CS2
    // can drop those attributes while the definition, the item id and its own
    // reapply flag all still look right (round restart, respawn, the stage-6 model
    // refresh), so none of the reset checks notice and the gloves render default.
    // Three loads, so a slow heartbeat is enough to catch it.
    bool PaintKitMissing(std::uintptr_t item, int paintKit)
    {
        AttributeVector_t* vector = GetAttributeVector(item);

        if (!vector || vector->size <= 0 || vector->size > 512 || !vector->data)
            return true;

        auto* attributes = reinterpret_cast<EconItemAttribute_t*>(vector->data);

        for (int i = 0; i < vector->size; ++i)
        {
            if (attributes[i].defIndex != ATTR_PAINT)
                continue;

            return static_cast<int>(attributes[i].value) != paintKit;
        }

        return true;
    }


    // Whether the pawn is carrying a defuse kit. False both when the field
    // cannot be resolved and when the kit is genuinely gone, so callers only act
    // on an observed transition rather than on a single read.
    //
    // A silent false is the worst outcome here: the kit edge is a transition, so a
    // read that always fails looks exactly like a pawn that never buys a kit, and
    // no log line says so. The first read per pawn therefore reports what was
    // actually seen - the pointer, the offset it came from and the raw byte - so
    // an unreadable services pointer can be told apart from a kit that is gone.
    std::uintptr_t g_defuserProbePawn = 0;

    bool HasDefuser(std::uintptr_t pawn)
    {
        if (!g_off.PAWN_ItemServices || !g_off.ISVC_HasDefuser)
            return false;

        std::uintptr_t services = 0;
        if (!SafeReadQword(pawn + g_off.PAWN_ItemServices, services) ||
            services < 0x10000)
        {
            if (pawn != g_defuserProbePawn)
            {
                g_defuserProbePawn = pawn;
                Log("[glove-runtime] m_pItemServices unreadable at 0x%llX (services=0x%llX); kit triggers stay off for this pawn",
                    static_cast<unsigned long long>(g_off.PAWN_ItemServices),
                    static_cast<unsigned long long>(services));
            }

            return false;
        }

        std::uint8_t defuser = 0;
        const bool read = SafeReadU8(services + g_off.ISVC_HasDefuser, defuser);

        if (!read && pawn != g_defuserProbePawn)
        {
            g_defuserProbePawn = pawn;
            Log("[glove-runtime] m_bHasDefuser unreadable at services=0x%llX + 0x%llX; kit triggers stay off for this pawn",
                static_cast<unsigned long long>(services),
                static_cast<unsigned long long>(g_off.ISVC_HasDefuser));
        }

        return read && defuser != 0;
    }

    bool FlagForRebuild(std::uintptr_t pawn)
    {
        if (!g_off.PAWN_NeedReapplyGloves)
        {
            // Every apply ends here, so without this byte nothing the game does
            // after our write is ever asked to rebuild.
            if (!g_rebuildFlagReported)
            {
                g_rebuildFlagReported = true;
                Log("[glove-runtime] m_bNeedToReApplyGloves unresolved; the game will not rebuild the gloves");
            }

            return false;
        }

        if (!SafeWriteU8(pawn + g_off.PAWN_NeedReapplyGloves, 1))
            return false;

        // Ours from here on, and it has to be cleared again once the game has had
        // its chance to consume it - otherwise the byte sits at 1 for the rest of
        // the match and the next real raise can no longer be told from ours.
        g_flagIsOurs = true;
        g_flagClearFrame = g_frame + FLAG_CONSUME_GRACE_FRAMES;

        return true;
    }

    // The pawn's model name, empty when it cannot be read.
    std::string ReadModelName(std::uintptr_t pawn)
    {
        std::string name;

        GloveModelRefresh::PawnModelName(reinterpret_cast<void*>(pawn), name);

        return name;
    }

    bool ClearGloveItem(std::uintptr_t pawn, std::uintptr_t item)
    {
        GloveAttributeManager::Remove(item);
        const bool definitionCleared =
            SafeWriteU16(item + g_off.EIV_ItemDefIndex, 0);
        const bool initializedCleared =
            SafeWriteU8(item + g_off.EIV_Initialized, 0);
        const bool rebuildRequested = FlagForRebuild(pawn);
        return definitionCleared && initializedCleared && rebuildRequested;
    }

    bool CallCreatePaintKit(std::uintptr_t item, int paintKit)
    {
        if (!pGloveCreatePaintKit || !item || paintKit <= 0)
            return false;

        void* result = nullptr;
        __try
        {
            result = pGloveCreatePaintKit(reinterpret_cast<void*>(item));
        }
        __except (1)
        {
            return false;
        }

        // A kit whose name isn't in the game's paint kit map keeps whatever name
        // the generated record carried, and the material for it never resolves
        // (the glove model then waits forever - black beads). Logged once a kit.
        if (result)
        {
            const char* expected = GlovePaintKitSchema::GetName(paintKit);
            const bool repaired = GlovePaintKitSchema::RepairGeneratedName(
                static_cast<GlovePaintKitRecord*>(result), paintKit);

            if (paintKit != g_lastReportedKit)
            {
                g_lastReportedKit = paintKit;

                const char* generated =
                    static_cast<GlovePaintKitRecord*>(result)->m_Name;

                Log("[gloves] paint kit %d: schema name %s (%s), generated \"%s\"",
                    paintKit, expected ? expected : "MISSING",
                    repaired ? "applied" : "not applied",
                    generated ? generated : "");
            }
        }
        else if (paintKit != g_lastReportedKit)
        {
            g_lastReportedKit = paintKit;
            Log("[gloves] paint kit %d: no record generated", paintKit);
        }

        return result != nullptr;
    }

    bool ApplyGloveItem(
        std::uintptr_t pawn,
        std::uintptr_t item,
        std::uint16_t definition,
        int paintKit,
        int seed,
        float wear)
    {
        if (!pawn || !item || !definition || !pGloveSetBodyGroup)
            return false;
        if (paintKit > 0 && !pGloveCreatePaintKit)
            return false;

        if (!SafeWriteU16(item + g_off.EIV_ItemDefIndex, definition) ||
            !SafeWriteI32(item + g_off.EIV_EntityQuality, 3))
            return false;

        GloveAttributeManager::Remove(item);
        if (paintKit > 0)
        {
            if (!GloveAttributeManager::Create(item, paintKit, wear, seed))
                return false;
            if (!CallCreatePaintKit(item, paintKit))
                return false;
        }

        if (!SafeWriteU32(item + g_off.EIV_ItemIDHigh,
                IsDefaultDefinition(definition) ? 0u : 0xFFFFFFFFu))
            return false;

        std::uint32_t controllerHandle = 0;
        if (SafeReadU32(pawn + g_off.PAWN_hController, controllerHandle) &&
            HandleValid(controllerHandle))
        {
            const std::uintptr_t controller = GetEntityByHandle(controllerHandle);
            std::uint64_t steamId = 0;
            if (controller && SafeReadQword(controller + g_off.CTRL_SteamID, steamId))
                SafeWriteU32(item + g_off.EIV_AccountID,
                    static_cast<std::uint32_t>(steamId & 0xFFFFFFFFull));
        }

        if (!SafeWriteU8(item + g_off.EIV_Initialized, 1) ||
            !SafeWriteU8(item + g_off.EIV_DisallowSOC, 0) ||
            !SafeWriteU8(item + g_off.EIV_RestoreCustom, 1))
            return false;

        bool bodyGroupApplied = false;
        __try
        {
            pGloveSetBodyGroup(reinterpret_cast<void*>(pawn),
                "first_or_third_person", 1);
            bodyGroupApplied = true;
        }
        __except (1)
        {
            bodyGroupApplied = false;
        }

        if (!bodyGroupApplied)
            return false;

        return FlagForRebuild(pawn);
    }

    void ConstructPaintKit(std::uintptr_t item)
    {
        if (!pGloveCreatePaintKit || !item)
            return;
        __try
        {
            pGloveCreatePaintKit(reinterpret_cast<void*>(item));
        }
        __except (1)
        {
        }
    }

    // RunGloves executes every frame, so Armory resolution is reported once per
    // change instead of per tick.
    void LogArmoryGloves(
        ArmoryInventory::ArmoryMatch match,
        std::uint8_t team,
        std::uint16_t definition,
        const std::string& detail)
    {
        const int current = static_cast<int>(match);
        if (current == g_lastArmoryLogMatch && team == g_lastArmoryLogTeam &&
            definition == g_lastArmoryLogDefinition)
            return;

        g_lastArmoryLogMatch = current;
        g_lastArmoryLogTeam = team;
        g_lastArmoryLogDefinition = definition;

        const char* teamLabel =
            (team == 2) ? "T" : (team == 3) ? "CT" : "unknown";

        if (match == ArmoryInventory::ArmoryMatch::None)
        {
            Log("[armory-gloves] nothing applied team=%s (%s)",
                teamLabel, detail.c_str());
            return;
        }

        Log("[armory-gloves] applied def=%u team=%s (%s)",
            definition, teamLabel, detail.c_str());
    }
}

void RunGloves(std::uintptr_t pawn)
{
    ++g_frame;
    g_appliedThisTick = false;
    g_identityChanged = false;

    if (!pawn)
        return;

    std::int32_t health = 0;
    if (!SafeReadI32(pawn + g_off.PAWN_Health, health))
        return;

    if (health <= 0)
    {
        g_lastHealth = 0;
        return;
    }

    // A respawn puts CS2's own (default) gloves back on the skeleton while the
    // glove item view still looks applied, so nothing else here notices and the
    // custom gloves stay gone for the round - the "CT gloves disappear from
    // round 3" report. Health leaving zero is the one respawn signal that held
    // up in the log, so it re-arms the apply.
    const bool respawned = g_lastHealth == 0;
    g_lastHealth = 1;

    const std::uintptr_t item = pawn + g_off.PAWN_EconGloves;
    std::uint8_t team = 0;
    float spawnTime = 0.0f;
    // An unresolved spawn-time field leaves the value at 0, so the gloves are
    // treated as not respawned rather than being rebuilt on every call.
    if (!SafeReadU8(pawn + g_off.PAWN_TeamNum, team) ||
        (g_off.PAWN_SpawnTime &&
            !SafeReadFloat(pawn + g_off.PAWN_SpawnTime, spawnTime)))
        return;

    // Only a plausible, stable spawn time may count as a respawn. A garbage or
    // constantly moving value is replaced by the last good one so it can never
    // drive the apply loop.
    const bool spawnTimeSane = spawnTime > 0.0f && spawnTime < 10000000.0f;

    if (!spawnTimeSane)
    {
        spawnTime = g_lastSpawnTime;
    }
    else if (spawnTime != g_lastSpawnTime)
    {
        // Counted per pawn instead of in a two-second burst: the field on this
        // build moves every ~80 seconds, so the old burst guard never tripped and
        // every move re-armed the apply - and, through that, wiped the weapon
        // model cache for the whole loadout.
        if (g_spawnMovePawn != pawn)
        {
            g_spawnMovePawn = pawn;
            g_spawnMovesForPawn = 0;
        }

        if (++g_spawnMovesForPawn > 2)
        {
            if (g_spawnTimeTrusted)
                Log("[glove-runtime] spawn time keeps moving (%.2f) - ignoring it for this session",
                    spawnTime);

            g_spawnTimeTrusted = false;
        }

        if (!g_spawnTimeTrusted)
            spawnTime = g_lastSpawnTime;
    }

    // In Armory mode the pawn's native glove view can never name an owned
    // instance: this function is the only writer of that view. The equipment
    // assignment for the team's gloves slot is the source of truth instead.
    const bool armoryMode =
        RuntimeModeState::Current() == RuntimeMode::Armory;

    std::uint16_t definition = 0;
    int paintKit = 0;
    int seed = 0;
    float wear = 0.0001f;

    if (armoryMode)
    {
        TargetSkin target{};
        std::string detail;
        const ArmoryInventory::ArmoryMatch match =
            ArmoryInventory::ResolveTargetForSlot("gloves", team, target, detail);

        if (match != ArmoryInventory::ArmoryMatch::None)
        {
            definition = target.defIndex;
            paintKit = target.paintKit;
            seed = (std::clamp)(target.resolvedSeed, 0, 1000);
            wear = (std::clamp)(target.wear, 0.0001f, 1.0f);
        }

        LogArmoryGloves(match, team, target.defIndex, detail);
    }
    else
    {
        for (const auto& [key, target] : g_targets)
        {
            (void)key;
            if (!IsGloveSlot(target.slot))
                continue;
            if (!((target.team == "T" && team == 2) ||
                  (target.team == "CT" && team == 3)))
                continue;

            definition = target.defIndex;
            paintKit = target.paintKit;
            seed = (std::clamp)(target.resolvedSeed, 0, 1000);
            wear = (std::clamp)(target.wear, 0.0001f, 1.0f);
            break;
        }
    }

    const bool customSelection = (armoryMode || g_enabled) && definition != 0;
    if (!customSelection)
    {
        // Nothing custom resolved for this team: the game's own gloves are the
        // answer. Said once per team instead of silently, because a team that
        // never gets here is the "default gloves on CT" report from the other end.
        if (g_appliedCustomGloves && g_lastUnresolvedTeam != team)
        {
            g_lastUnresolvedTeam = team;
            Log("[glove-runtime] no custom gloves for team %u; leaving the game's",
                team);
        }

        if (!g_appliedCustomGloves)
            return;
        definition = DefaultDefinition(team);
        if (!definition)
            return;
        paintKit = 0;
        seed = 0;
        wear = 0.0001f;
    }

    std::uint16_t currentDefinition = 0;
    SafeReadU16(item + g_off.EIV_ItemDefIndex, currentDefinition);
    if (customSelection && paintKit > 0 && currentDefinition == definition)
        ConstructPaintKit(item);

    const std::uint64_t now = NowMs();
    const bool configChanged = definition != g_lastDefinition ||
        paintKit != g_lastPaintKit || seed != g_lastSeed || wear != g_lastWear;
    const bool teamChanged = g_lastTeam != 0xFF && team != g_lastTeam;
    const bool pawnChanged = pawn != g_lastPawn;
    const bool spawnChanged = spawnTime != g_lastSpawnTime;

    std::uint8_t needReapply = 0;
    std::uint8_t initialized = 0;
    std::uint32_t itemIdHigh = 0;
    SafeReadU8(pawn + g_off.PAWN_NeedReapplyGloves, needReapply);
    SafeReadU8(item + g_off.EIV_Initialized, initialized);
    SafeReadU32(item + g_off.EIV_ItemIDHigh, itemIdHigh);

    // m_bNeedToReApplyGloves ownership.
    //
    // The old test read the byte's level - "set, and more than three frames since
    // we last wrote" - as "the game raised it". After our own apply that is true
    // again about every fourth frame for as long as the byte stays set, so the
    // whole item view and the flag were rewritten continuously while CS2 was
    // rebuilding the glove model from them: the flicker, and the windows in which
    // the view is mid-write when the game reads it.
    //
    // Now only a raise we did not make counts as a reset, and a byte that is
    // still ours four frames after the write is one this build never consumes -
    // it is cleared, so the next raise is an edge again.
    if (!needReapply)
    {
        g_flagIsOurs = false;
    }
    else if (g_flagIsOurs && g_frame >= g_flagClearFrame)
    {
        g_flagIsOurs = false;
        SafeWriteU8(pawn + g_off.PAWN_NeedReapplyGloves, 0);
        needReapply = 0;
    }

    const bool flagRaisedByGame = needReapply != 0 && !g_flagIsOurs &&
        g_frame > g_lastWriteFrame + OWN_FLAG_FRAMES;
    const std::uint32_t expectedIdHigh =
        IsDefaultDefinition(definition) ? 0u : 0xFFFFFFFFu;
    const bool itemWasReset = customSelection &&
        (currentDefinition != definition || !initialized ||
         itemIdHigh != expectedIdHigh || flagRaisedByGame);

    if (spawnTime != g_followUpSpawnTime)
    {
        g_followUpSpawnTime = spawnTime;
        g_spawnSeenAt = now;
        g_followUpIndex = 0;
    }

    // A respawn is a new set of arms.
    //
    // CS2 rebuilds the player model at the round start and puts its own gloves
    // back on it, while the write from the respawn frame is already behind that. Nothing
    // re-armed the follow-up chain afterwards, because it is keyed on the
    // spawn-time field and that field is ignored on this build (it is forced to
    // the last good value, so it never looks like a new spawn again). The first
    // write of the round was therefore the only one - the CT gloves were default
    // from about the third round on. Health leaving zero is the signal that does
    // hold up, so it re-arms the chain: 0.4 / 1.2 / 3 s after the spawn, once
    // CS2 has finished its own round start, the gloves are written again.
    if (respawned)
    {
        g_followUpSpawnTime = spawnTime;
        g_spawnSeenAt = now;
        g_followUpIndex = 0;
    }

    bool followUp = false;
    if (customSelection && g_followUpIndex < std::size(FOLLOW_UP_DELAYS_MS) &&
        now - g_spawnSeenAt >= FOLLOW_UP_DELAYS_MS[g_followUpIndex])
    {
        followUp = true;
        ++g_followUpIndex;
    }

    // Defuse kit bought / sold. A new pawn starts the tracking over, because dying
    // with a kit is not selling it.
    if (pawnChanged)
    {
        g_haveDefuserState = false;
        g_kitRefreshAt = 0;
        g_kitSoldPawn = 0;
    }

    const bool hasDefuser = HasDefuser(pawn);
    const bool kitChanged = g_haveDefuserState && hasDefuser != g_lastHasDefuser;

    g_lastHasDefuser = hasDefuser;
    g_haveDefuserState = true;

    bool modelSwapFollowUp = false;

    if (customSelection && kitChanged)
    {
        Log("[glove-runtime] defuse kit %s (def=%u)",
            hasDefuser ? "bought" : "sold", definition);

        // Buying a kit needs nothing beyond the normal apply. Selling one does not
        // fix itself by re-applying: CS2 rebuilds the player model and leaves the
        // gloves it drew on the new skeleton in place of ours. A one-frame swap
        // makes the game raise m_bNeedToReApplyGloves by itself, and the reset
        // check above answers that raise.
        if (!hasDefuser)
        {
            g_kitRefreshAt = now + KIT_SOLD_REFRESH_DELAY_MS;
            g_kitSoldPawn = pawn;
        }
    }

    // The swap also carries the spawn follow-ups of a pawn that sold a kit.
    if (followUp && g_kitSoldPawn == pawn)
    {
        followUp = false;
        modelSwapFollowUp = true;
    }

    if (g_kitRefreshAt != 0 && now >= g_kitRefreshAt)
    {
        g_kitRefreshAt = 0;

        if (customSelection)
            modelSwapFollowUp = true;
    }

    if (modelSwapFollowUp)
    {
        Log("[glove-runtime] kit recovery: swapping the player model for one frame");
        GloveModelRefresh::Request();
    }

    if (teamChanged)
    {
        g_clearFrames = CLEAR_FRAMES;
        g_lastTeam = team;
    }

    if (respawned && customSelection)
        Log("[glove-runtime] respawn detected; re-applying gloves def=%u", definition);

    if (configChanged || teamChanged || pawnChanged || spawnChanged ||
        itemWasReset || followUp || respawned)
        g_updateFrames = APPLY_FRAMES;

    if (g_clearFrames > 0)
    {
        if (!ClearGloveItem(pawn, item))
        {
            Log("[glove-runtime] clear failed");
            g_clearFrames = 0;
            return;
        }
        --g_clearFrames;
        g_lastWriteFrame = g_frame;
        g_lastDefinition = 0;
        g_lastPaintKit = -1;
        g_lastSeed = -1;
        g_lastWear = -1.0f;
        g_lastTeam = team;
        return;
    }

    // Heartbeat: while the custom gloves are selected, look once a second at the
    // view's paint kit. A missing kit means CS2 rebuilt the view behind us, which
    // is the "gloves went default mid-round" case, and it needs another apply.
    if (customSelection && paintKit > 0 && g_updateFrames <= 0 &&
        now - g_lastVerifyMs >= VERIFY_INTERVAL_MS)
    {
        g_lastVerifyMs = now;

        if (PaintKitMissing(item, paintKit))
        {
            Log("[glove-runtime] paint kit gone; re-applying def=%u paint=%d",
                definition, paintKit);
            g_updateFrames = APPLY_FRAMES;
        }
    }

    // A rebuilt model. The agent swap, the stage-6 refresh swap and CS2's own
    // round start all put their own gloves back on the skeleton, and the item
    // view still reads as ours - the definition, the item id, the attribute list
    // and the reapply byte are all unchanged, so no reset check above notices and
    // the arms stay default until the next respawn or team change. Two signals:
    // the rebuild the agent / refresh paths report directly, and the model name
    // the heartbeat compares.
    if (customSelection && g_updateFrames <= 0)
    {
        const bool reported = g_rebuildPawn == pawn &&
            now >= g_rebuildAtMs &&
            now - g_rebuildAtMs <= MODEL_REBUILD_GRACE_MS;

        if (reported)
        {
            g_rebuildPawn = 0;

            if (now - g_lastRebuildLogMs >= 2000)
            {
                g_lastRebuildLogMs = now;
                Log("[glove-runtime] model rebuilt; re-dressing gloves def=%u",
                    definition);
            }

            g_updateFrames = APPLY_FRAMES;
        }
        else if (now - g_lastModelCheckMs >= MODEL_VERIFY_INTERVAL_MS)
        {
            g_lastModelCheckMs = now;

            const std::string current = ReadModelName(pawn);

            // An unreadable name is not a rebuild: the last one stands, and the
            // next check reads it again.
            if (!current.empty())
            {
                const bool changed = g_modelNamePawn == pawn &&
                    !g_modelName.empty() && current != g_modelName;

                const std::string previous = g_modelName;

                g_modelNamePawn = pawn;
                g_modelName = current;

                if (changed)
                {
                    Log("[glove-runtime] model changed (%s -> %s); re-dressing gloves def=%u",
                        previous.c_str(), current.c_str(), definition);

                    g_updateFrames = APPLY_FRAMES;
                }
            }
        }
    }


    if (g_updateFrames <= 0)
        return;

    if (!ApplyGloveItem(pawn, item, definition, paintKit, seed, wear))
    {
        Log("[glove-runtime] apply failed def=%u paint=%d", definition, paintKit);
        g_updateFrames = 0;
        return;
    }

    g_appliedThisTick = true;
    g_identityChanged =
        g_appliedDefinition != definition ||
        (g_appliedTeam != 0xFF && g_appliedTeam != team);
    g_appliedDefinition = definition;
    g_appliedTeam = team;
    --g_updateFrames;
    g_lastWriteFrame = g_frame;
    g_lastPawn = pawn;
    g_lastDefinition = definition;
    g_lastPaintKit = paintKit;
    g_lastSeed = seed;
    g_lastWear = wear;
    g_lastSpawnTime = spawnTime;
    g_lastTeam = team;
    g_appliedCustomGloves = customSelection;

}

void ResetGloves()
{
    g_appliedCustomGloves = false;
    g_appliedThisTick = false;
    g_lastPawn = 0;
    g_lastDefinition = 0;
    g_lastPaintKit = -1;
    g_lastSeed = -1;
    g_lastWear = -1.0f;
    g_lastSpawnTime = -1.0f;
    g_lastTeam = 0xFF;
    g_updateFrames = 0;
    g_clearFrames = 0;
    g_frame = 0;
    g_lastWriteFrame = 0;
    g_followUpSpawnTime = -1.0f;
    g_spawnSeenAt = 0;
    g_followUpIndex = 0;
    g_lastVerifyMs = 0;
    g_spawnTimeTrusted = true;
    g_spawnMovePawn = 0;
    g_spawnMovesForPawn = 0;
    g_appliedDefinition = 0;
    g_appliedTeam = 0xFF;
    g_identityChanged = false;

    // g_lastHealth deliberately survives: it is the respawn edge, and a pawn
    // reset (which is what calls this) happens on the very frames a death is
    // being processed. Wiping it here erased the only signal that had held up -
    // of 25 CT deaths that were followed by a pawn reset, none produced a
    // "respawn detected", while all 41 that were not produced one.

    g_kitRefreshAt = 0;
    g_kitSoldPawn = 0;
    g_haveDefuserState = false;
    g_lastHasDefuser = false;
    g_defuserProbePawn = 0;

    g_flagIsOurs = false;
    g_flagClearFrame = 0;
    g_lastArmoryLogMatch = -1;
    g_lastArmoryLogTeam = 0xFF;
    g_lastArmoryLogDefinition = 0;
    g_lastReportedKit = -1;
    g_lastRebuildLogMs = 0;
    g_rebuildFlagReported = false;
    g_lastUnresolvedTeam = 0xFF;
    g_modelNamePawn = 0;
    g_modelName.clear();
    g_lastModelCheckMs = 0;
    g_rebuildPawn = 0;
    g_rebuildAtMs = 0;

    // A record for an address CS2 has since recycled would make the attribute
    // manager refuse that address for the rest of the session.
    GloveAttributeManager::Reset();
}

// The agent pass and the stage-6 model refresh both replace the pawn's model,
// which carries the glove bodygroup off with it. Neither of them can know what
// the glove routine believes it has already done, so they say so here.
void NotifyGloveModelRebuild(std::uintptr_t pawn)
{
    if (!pawn)
        return;

    g_rebuildPawn = pawn;
    g_rebuildAtMs = NowMs();

    // The stored name is stale from here on: comparing against it would read the
    // swap back as no change at all.
    g_modelNamePawn = 0;
    g_modelName.clear();
}

bool GloveAppliedThisTick()
{
    return g_appliedThisTick;
}

bool GloveIdentityChangedThisTick()
{
    return g_identityChanged;
}

// A lineup character's glove item: the same identity the in-match path writes,
// without the pawn half (body group, rebuild flag) - there is no pawn on those
// screens, and the character is built from this item.
bool DressGloveItemView(std::uintptr_t item, std::uint16_t definition,
                        int paintKit, int seed, float wear,
                        std::uint32_t accountId, std::uint32_t idLow)
{
    if (!item || !definition)
        return false;

    if (paintKit > 0 && !pGloveCreatePaintKit)
        return false;

    if (!SafeWriteU16(item + g_off.EIV_ItemDefIndex, definition) ||
        !SafeWriteI32(item + g_off.EIV_EntityQuality, 3))
        return false;

    GloveAttributeManager::Remove(item);

    if (paintKit > 0)
    {
        if (!GloveAttributeManager::Create(item, paintKit, wear, seed))
            return false;

        ConstructPaintKit(item);
    }

    // The gloves don't even change model without an owner: the changer's own
    // write carries the local account id.
    if (accountId)
        SafeWriteU32(item + g_off.EIV_AccountID, accountId);

    // A lineup item gets its own id (Lootline's way): the skin material manager
    // otherwise treats it as your in-match item and its material waits for the
    // in-match one, which these screens never draw.
    if (idLow && g_off.EIV_ItemIDLow)
        SafeWriteU32(item + g_off.EIV_ItemIDLow, idLow);

    return SafeWriteU32(item + g_off.EIV_ItemIDHigh, 0xFFFFFFFFu) &&
           SafeWriteU8(item + g_off.EIV_Initialized, 1) &&
           SafeWriteU8(item + g_off.EIV_DisallowSOC, 0) &&
           SafeWriteU8(item + g_off.EIV_RestoreCustom, 1);
}
