// n1ssan-dll / src/hooks/frame_stage.cpp
// Verbatim n1ssan-matchdetect v1.1 logic + match state machine + skin apply.
//
// Matchdetect parts kept IDENTICAL:
//   - vtable overwrite on Source2Client002 slot 36
//   - dwLocalPlayerPawn direct read
//   - dwLocalPlayerController → m_hPlayerPawn → ResolveEntity
//   - stage histogram tracking
//   - Snapshot() every 5s
//
// Additions:
//   - match state machine: IDLE ↔ IN_MATCH, logged on transition
//   - skin apply pipeline while IN_MATCH
//   - AutoOffsets: runtime-resolved addresses preferred over hardcoded RVAs

#include "hooks/frame_stage.h"
#include "config/feature_flags.h"
#include "diagnostics/selftest.h"
#include "sdk/entities.h"
#include "sdk/functions.h"
#include "sdk/handles.h"
#include "sdk/item_view.h"
#include "skin/dispatch.h"
#include "skin/gloves.h"
#include "skin/stattrak_counter.h"
#include "skin/agents.h"
#include "config/offsets.h"
#include "config/auto_offsets.h"
#include "diagnostics/log.h"
#include "diagnostics/armory_status.h"
#include "inventory/loadout.h"
#include "memory/access.h"
#include "memory/scanner.h"
#include "hooks/knife_animation.h"
#include "hooks/lineup.h"
#include "inventory/plan_a.h"
#include "inventory/armory_inventory.h"
#include "inventory/auto_accept.h"
#include "inventory/native_equipment.h"
#include "inventory/attachments.h"
#include "inventory/charm.h"
#include "inventory/native_apply.h"
#include "inventory/loot_socache.h"
#include "inventory/tools.h"
#include "inventory/runtime_mode.h"
#include "online/online.h"
#include "skin/apply.h"
#include "sdk/scene_node.h"
#include "skin/glove_model_refresh.h"

#include <windows.h>
#include <cstdint>
#include <atomic>
#include <cmath>

// ---- matchdetect offsets (fallback if AutoOffsets hasn't resolved yet) ----
static constexpr uintptr_t RVA_PLOCALPLAYERCONTROLLER = 0x253EEF8;
static constexpr uintptr_t RVA_LOCALPLAYERPAWN_LOCAL = 0x25676D8;
static constexpr uintptr_t RVA_ENTITY_LIST_LOCAL = 0x271C8B8;
static constexpr uintptr_t GES_OFF_HIGHEST_ENTITY = 0x2120;
static constexpr uintptr_t GES_OFF_CHUNK_TABLE = 0x10;
static constexpr uintptr_t GES_OFF_CHUNK_STRIDE = 0x70;
static constexpr uint32_t  CTRL_OFF_PLAYERPAWN = 0x92C;
static constexpr uintptr_t CTRL_OFF_CONNECTED = 0x6F4;   // PlayerConnectedState: 0 = Connected
static constexpr uintptr_t CTRL_OFF_PAWN_ALIVE = 0x934;  // CCSPlayerController::m_bPawnIsAlive
static constexpr uintptr_t PAWN_OFF_HEALTH = 0x34C;
static constexpr int       VT_SOURCE2CLIENT_FSN = 36;
static constexpr uint64_t SKIN_APPLY_INTERVAL_MS = 250;

// While dead only the frames right after the kill are left alone; after that the
// pass resumes slowly, so the death camera and the spectated viewmodel keep the
// skins. Skipping the whole death camera was what made a gun "sometimes" show
// the default skin.
static constexpr uint64_t SKIN_APPLY_DEAD_INTERVAL_MS = 1000;
static constexpr uint64_t APPLY_DEAD_QUIET_MS = 400;

// Death is the one moment CS2 tears the weapon, econ and loadout graph down at
// once. The inventory / native-loadout pass and the shared regenerate are left
// alone from the kill until the pawn is back and has settled for this long:
// neither is visible on the death camera, and both create and equip items while
// the engine is destroying them.
static constexpr uint64_t DEATH_SETTLE_MS = 5000;
static uint64_t g_deathSettleUntilMs = 0;

// A team change replaces the player model, the gloves and the first-person
// viewmodel in one go. The 20:56 session (v4.6) ended two frames after the
// switch to T, right after the T glove paint wiped the weapon model cache: the
// pass that followed would have rebuilt every weapon's material on a viewmodel
// CS2 was still swapping. Model work is therefore held until the game has
// finished its own swap. Nothing is visible for those 1.5 s - the switch
// happens on the team intro, and the skins arrive right after it.
static constexpr uint64_t TEAM_SETTLE_MS = 3000;
static uint64_t g_teamSettleUntilMs = 0;
static int32_t  g_lastTeamNum = -1;
// A switch whose hold has not yet released a pass. The first pass the hold
// releases writes the weapons before the stage-7 glove pass has dressed the new
// team, and the glove identity change then drops the weapon cache on the next
// frame and rebuilds every weapon again. That second build is the gloves and
// the knife arriving, then re-rendering a moment later. One pass is spent
// letting the gloves land instead, so every weapon is built once.
static bool     g_teamSettlePending = false;

// Feeds the local pawn's team into the settle window and answers whether model
// work (gloves, agent, weapon materials) is still held.
static bool TeamModelWorkHeld(uintptr_t pawn, uint64_t now)
{
    uint8_t team = 0;

    if (pawn > 0x10000 &&
        SafeReadU8(pawn + g_off.PAWN_TeamNum, team) &&
        (team == 2 || team == 3))
    {
        if (g_lastTeamNum >= 0 && static_cast<int32_t>(team) != g_lastTeamNum)
        {
            g_teamSettleUntilMs = now + TEAM_SETTLE_MS;
            g_teamSettlePending = true;

            Log("[team-switch] team %d -> %d: no hold, applying at once",
                static_cast<int>(g_lastTeamNum), static_cast<int>(team));
        }

        g_lastTeamNum = static_cast<int32_t>(team);
    }

    // Lootline has no hold here: its Run() writes the new side's gloves and
    // weapons on the first frame it sees the new pawn, and that is why a side
    // that starts the half never comes up bare. The switch is still logged
    // above (the crash reports need it), but nothing is held back any more.
    (void)now;
    return false;
}

bool TeamSwitchSettling()
{
    // The hold this reported is gone (see above). The agent changer asks this
    // before it renames the player model; Lootline's RunAgentChanger has no
    // such gate.
    return false;
}

// ---- menu / match flag ---------------------------------------------------
// Written once per frame stage by the pass below and read by the render
// thread's overlay, which must not do memory reads of its own. False is the
// safe default: before anything is known the game is treated as being on the
// main menu.
static std::atomic<bool> g_inActiveMatch{ false };

bool InActiveMatch()
{
    return g_inActiveMatch.load(std::memory_order_relaxed);
}

void TraceSwitch(const char* what)
{
    // The settle window and a few seconds after it: that is the span every crash
    // so far happened in, and the only span that can afford the extra lines.
    if (g_teamSettleUntilMs != 0 &&
        GetTickCount64() < g_teamSettleUntilMs + 5000)
    {
        Log("[trace] %s", what ? what : "?");
    }
}

// A death only counts as a match death while the player was in a match this
// recently. Without this window the guard armed at the main menu too, where the
// pawn is never alive, so it stayed on for as long as the menu was open and the
// Armory's staged items were never adopted: no item was ever created, so nothing
// could be equipped and no skin was applied anywhere.
static constexpr uint64_t MATCH_DEATH_WINDOW_MS = 30000;

// A match accepted, a map loaded or a round started: every equipped weapon is
// written during this window, before the player could ask for it by switching.
static constexpr uint64_t EAGER_WINDOW_MS = 4000;

// A full sweep is expected to finish inside the eager window, so it may spend far
// longer per pass while the map or the round is loading.
//
// 40 ms was too long to hold the game thread for: during a round start this runs
// every 150 ms, i.e. more than a quarter of the main thread spent in the pass at
// the exact moment CS2 is also settling the new round and the net channel needs
// that thread. The sweep is not lost by being cheaper - the cursor carries the
// remaining weapons into the next pass - so the budget is now 15 ms and the eager
// cadence 200 ms, which is the same writes spread over a few more frames.
static constexpr uint64_t APPLY_PASS_BUDGET_EAGER_MS = 15;

// Faster than the normal cadence, but not every frame: the two minutes of freeze
// time a round gives are enough to sweep everything without paying a 40 ms pass
// on each of several hundred frames.
static constexpr uint64_t SKIN_APPLY_EAGER_INTERVAL_MS = 200;
static uint64_t g_eagerUntilMs = 0;
static uint64_t g_deadSinceMs = 0;

// A spawn does not start the sweep on its own frame any more.
//
// Lootline's WatchSpawn (unboxer.cpp:6205) only records the spawn it sees and
// schedules its reapply for later - `g_spawnReapplyMs[] = { 600 }`
// (unboxer.cpp:6132), configurable, up to eight times. The pass that writes the
// weapons is an ordinary one, run from panorama's frame. Writing every weapon on
// the exact frame the pawn comes back is the pass that landed on CS2 tearing the
// previous round down: the 2026-11-27/28 sessions all end on
// "[apply-eager] respawn: full sweep for the new round" and then die in
// panorama.dll, a few frames into the new round.
static constexpr uint64_t SPAWN_REAPPLY_DELAY_MS = 600;
static uint64_t g_spawnReapplyAtMs = 0;

// Published by the frame-stage hook for the main-thread tick: the Armory's own
// inventory work is allowed in the menus only, never around a death and never
// while the next round is loading.
static std::atomic_bool g_armoryWorkAllowed{ false };
static std::atomic<uintptr_t> g_onlinePawn{ 0 };
static std::atomic_bool g_onlineInMatch{ false };

// How long after the first frame-stage call the Armory's inventory work waits.
//
// The 2026-11-28 20:46 session (v7.25) died in CS2's own per-frame network
// update (networksystem.dll+0x4C5B4, a null read at +0x368, called out of
// engine2.dll) while the first adoption was handing the inventory its 190
// items; the v7.13 note in tools.cpp is the same failure from SO_UPDATED
// writes during a load. Nothing of ours touches the inventory until the client
// has been up this long.
static constexpr uint64_t ARMORY_SETTLE_AFTER_INJECTION_MS = 20000;
static uint64_t g_firstFrameMs = 0;

// Home-screen stability for the Armory's first adoption.
//
// A cold boot renders frames long before the Game Coordinator has finished
// connecting and fetching the inventory: the 2026-12-10 22:08 session died in
// networksystem.dll (null read at +0x368) one second after the first
// replacement ran at the 20-second settle mark above. The commit therefore
// also waits until the observable menu state - sign-on, connection, background
// scene, match state and the pawn - has been quiet for this long. The max
// wait is the fallback for a build whose signals never read as settling: the
// load eventually runs instead of never running.
static constexpr uint64_t ARMORY_MENU_QUIET_MS = 10000;
static constexpr uint64_t ARMORY_BOOT_MAX_WAIT_MS = 120000;
// Game thread only: when the menu state last changed, and the key it changed from.
static uint64_t g_lastBootActivityMs = 0;
static int64_t  g_lastBootKey = -1;

// ---- matchdetect state (verbatim) ----
typedef void(__fastcall* Fsn_t)(void* client, int stage);
static Fsn_t    g_origFsn = nullptr;
static uintptr_t g_hookTarget = 0;

static volatile LONG g_fsnCount = 0;
static volatile LONG g_stage5Count = 0;
static volatile LONG g_lastStage = -1;
static volatile LONG g_stageHistogram[16] = {};

static bool g_gloveUpdatePending = false;

// ---- match state ----
enum class MatchState { IDLE, IN_MATCH };
static MatchState g_matchState = MatchState::IDLE;
static uint64_t   g_lastDetectLogMs = 0;
static uint64_t   g_lastInMatchMs = 0;
static uint64_t   g_lastApplyMs = 0;
static uintptr_t g_lastModelCachePawn = 0;
// Spawn-time refresh is guarded: see the burst check in FsnDetour.

// ---- global-address helpers: prefer AutoOffsets, fall back to RVA ----
static uintptr_t CtrlGlobalAddr(const ModuleInfo& client)
{
    return AutoOffsets::g_localPlayerController
        ? AutoOffsets::g_localPlayerController
        : (client.base + RVA_PLOCALPLAYERCONTROLLER);
}
static uintptr_t PawnGlobalAddr(const ModuleInfo& client)
{
    return AutoOffsets::g_localPlayerPawn
        ? AutoOffsets::g_localPlayerPawn
        : (client.base + RVA_LOCALPLAYERPAWN_LOCAL);
}
static uintptr_t EntityListGlobalAddr(const ModuleInfo& client)
{
    return AutoOffsets::g_entityList
        ? AutoOffsets::g_entityList
        : (client.base + RVA_ENTITY_LIST_LOCAL);
}

// ---- matchdetect ResolveEntity (verbatim) ----
static uintptr_t ResolveEntity(uintptr_t entitySystem, uint32_t handle, const ModuleInfo& client)
{
    if (!entitySystem || !handle || handle == 0xFFFFFFFF) return 0;
    uint32_t idx = handle & 0x7FFF;
    if (idx == 0 || idx == 0x7FFF) return 0;
    uint32_t chunkIdx = idx >> 9;
    uint32_t idxInChunk = idx & 0x1FF;

    uintptr_t chunk = 0;
    if (!SafeReadQword(entitySystem + (size_t)chunkIdx * 8 + GES_OFF_CHUNK_TABLE, chunk) || !chunk)
        return 0;
    uintptr_t ent = 0;
    if (!SafeReadQword(chunk + (size_t)idxInChunk * GES_OFF_CHUNK_STRIDE, ent) || !ent)
        return 0;
    uintptr_t vt = 0;
    if (!SafeReadQword(ent, vt) || !client.inside(vt))
        return 0;
    return ent;
}

// ---- matchdetect Snapshot (verbatim, with auto-offset addresses) ----
static void Snapshot()
{
    ModuleInfo client = GetClientModule();
    if (!client.valid()) { Log("[snap] client.dll missing"); return; }

    Log("[snap] fsnCount=%ld lastStage=%ld stage5Count=%ld",
        (long)g_fsnCount, (long)g_lastStage, (long)g_stage5Count);
    Log("[snap] stage histogram:");
    for (int i = 0; i < 16; ++i)
    {
        LONG c = g_stageHistogram[i];
        if (c > 0) Log("[snap]   stage %2d: %ld frames", i, (long)c);
    }

    uintptr_t ctrlGlobal = CtrlGlobalAddr(client);
    uintptr_t pawnGlobal = PawnGlobalAddr(client);

    uintptr_t ctrl = 0, pawn = 0;
    bool ctrlOk = SafeReadQword(ctrlGlobal, ctrl);
    bool pawnOk = SafeReadQword(pawnGlobal, pawn);

    Log("[snap] dwLocalPlayerController @ 0x%p -> 0x%p %s",
        (void*)ctrlGlobal, (void*)ctrl, ctrlOk ? "" : "(read failed)");
    Log("[snap] dwLocalPlayerPawn       @ 0x%p -> 0x%p %s",
        (void*)pawnGlobal, (void*)pawn, pawnOk ? "" : "(read failed)");

    if (pawn > 0x10000)
    {
        uintptr_t vt = 0;
        bool vtOk = SafeReadQword(pawn, vt) && client.inside(vt);
        uint32_t health = 0;
        SafeReadU32(pawn + PAWN_OFF_HEALTH, health);
        Log("[snap] pawn: vtable=0x%p inClient=%d health=%u",
            (void*)vt, (int)vtOk, health);
    }
    else
    {
        Log("[snap] pawn: null or below 0x10000 - not spawned");
    }

    if (ctrl > 0x10000)
    {
        uintptr_t vt = 0;
        bool vtOk = SafeReadQword(ctrl, vt) && client.inside(vt);
        uint32_t h = 0;
        SafeReadU32(ctrl + CTRL_OFF_PLAYERPAWN, h);
        uint32_t idx = h & 0x7FFF;
        Log("[snap] ctrl: vtable=0x%p inClient=%d m_hPlayerPawn@0x%X = 0x%08X (idx=%u)",
            (void*)vt, (int)vtOk, CTRL_OFF_PLAYERPAWN, h, idx);
    }
    else
    {
        Log("[snap] ctrl: null or below 0x10000 - not connected");
    }

    uintptr_t elGlobal = EntityListGlobalAddr(client);
    uintptr_t el = 0;
    if (SafeReadQword(elGlobal, el) && el > 0x10000)
    {
        uint32_t highest = 0;
        SafeReadU32(el + GES_OFF_HIGHEST_ENTITY, highest);
        Log("[snap] entitySystem @ 0x%p = 0x%p highestEntityIndex=%u",
            (void*)elGlobal, (void*)el, highest);

        int valid = 0;
        for (int i = 1; i <= 16; ++i)
            if (ResolveEntity(el, (uint32_t)i, client)) valid++;
        Log("[snap] entity resolution: %d/16 of indices 1..16 valid", valid);
    }
    else
    {
        Log("[snap] entitySystem: null");
    }

    if (ctrl > 0x10000 && el > 0x10000)
    {
        uint32_t h = 0;
        SafeReadU32(ctrl + CTRL_OFF_PLAYERPAWN, h);
        if (h != 0 && h != 0xFFFFFFFF)
        {
            uintptr_t resolved = ResolveEntity(el, h, client);
            Log("[snap] ctrl->pawn handle resolve: 0x%08X -> 0x%p", h, (void*)resolved);
        }
    }

    Log("[snap] ----------------------------------------");
}

// ---- matchdetect-style pawn resolution (auto-offset aware) ----
static uintptr_t MatchdetectGetPawn()
{
    ModuleInfo client = GetClientModule();
    if (!client.valid()) return 0;

    uintptr_t ctrl = 0, pawn = 0;
    SafeReadQword(CtrlGlobalAddr(client), ctrl);
    SafeReadQword(PawnGlobalAddr(client), pawn);

    // Prefer controller → handle → resolve: that path reflects in-match pawn changes
    if (ctrl >= 0x10000)
    {
        uint32_t h = 0;
        SafeReadU32(ctrl + CTRL_OFF_PLAYERPAWN, h);
        if (h != 0 && h != 0xFFFFFFFF)
        {
            uintptr_t el = 0;
            if (SafeReadQword(EntityListGlobalAddr(client), el) && el > 0x10000)
            {
                uintptr_t resolved = ResolveEntity(el, h, client);
                if (resolved > 0x10000) return resolved;
            }
        }
    }

    // Fallback: direct pawn read
    if (pawn > 0x10000) return pawn;

    return 0;
}

// ---- network connection state (engine2!NetworkGameClient) ----
// A pawn can outlive a match and the main menu itself runs a background map, so
// the pawn heuristic alone can stay latched in "in match". The network client
// reports SIGNONSTATE_FULL (6) only for a real session; the menu's background
// map carries its own flag.
//
// The global that holds the client used to be a hardcoded engine2 RVA
// (0x9B88C0). The 2026-12-18 CS2 update moved it and zeroed the old slot, so
// ReadNetworkState failed every frame: the quiet-menu gate saw a constant
// "unavailable" state, released the first Armory inventory pass at the 20 s
// settle mark while the Game Coordinator was still connecting, and CS2 died in
// networksystem.dll+0x4C5B4. The global is now discovered once per process by
// scanning engine2's .data for the object (engine2 vtable + plausible
// sign-on / max-clients fields) and cached, so the next update does not have to
// move it back by hand. The background-map byte lived in engine2's .text in the
// old build and is no longer readable there; when it is unknown the match test
// falls back to the pawn heuristic.
static constexpr uintptr_t NET_OFF_SIGNON_STATE = 0x230;
static constexpr uintptr_t NET_OFF_MAX_CLIENTS = 0x240;

struct NetworkState
{
    bool available = false;
    bool backgroundKnown = false;
    int32_t signOn = -1;
    int32_t maxClients = 0;
    bool backgroundMap = false;
};

static uintptr_t g_networkClientRva = 0;
static uint64_t  g_networkScanAtMs = 0;

// One pass over engine2's .data section for a pointer whose target looks like
// the network game client: a vtable inside engine2 (before .data) and a
// sign-on / max-clients pair within their enums at the known field offsets.
static uintptr_t FindNetworkGameClientRva(const ModuleInfo& engine)
{
    uint32_t lfanew = 0;
    if (!SafeReadU32(engine.base + 0x3C, lfanew) || lfanew == 0 || lfanew > 0x1000)
        return 0;

    const uintptr_t nt = engine.base + lfanew;
    uint16_t sectionCount = 0;
    uint16_t optionalSize = 0;

    if (!SafeReadU16(nt + 6, sectionCount) || !SafeReadU16(nt + 20, optionalSize) ||
        sectionCount == 0 || sectionCount > 96)
    {
        return 0;
    }

    const uintptr_t sectionTable = nt + 24 + optionalSize;

    for (uint16_t i = 0; i < sectionCount; ++i)
    {
        const uintptr_t entry = sectionTable + (uintptr_t)i * 40;
        uint32_t nameLo = 0;
        uint32_t nameHi = 0;

        if (!SafeReadU32(entry, nameLo) || !SafeReadU32(entry + 4, nameHi))
            return 0;

        // ".data\0\0"
        if (nameLo != 0x7461642Eu || (nameHi & 0xFFu) != 0x61u)
            continue;

        uint32_t virtualSize = 0;
        uint32_t virtualAddress = 0;

        if (!SafeReadU32(entry + 8, virtualSize) || !SafeReadU32(entry + 12, virtualAddress))
            return 0;

        if (virtualSize == 0 || virtualAddress == 0 || virtualAddress >= engine.size)
            return 0;

        const uintptr_t dataStart = engine.base + virtualAddress;
        const uintptr_t dataEnd = dataStart + virtualSize;
        const uintptr_t vtableCeiling = dataStart;

        // The client has more than one pointer to it in .data (a second global
        // and member pointers). The one this code used before the 2026-12-18
        // update sat at 0x9B88C0 and moved only a few pages (0x9AFB70), so the
        // candidate nearest that old slot wins. maxClients > 0 also keeps
        // unrelated zero-filled objects out of the match.
        constexpr uintptr_t OLD_RVA = 0x9B88C0;
        uintptr_t bestRva = 0;
        uintptr_t bestDistance = ~static_cast<uintptr_t>(0);

        for (uintptr_t slot = dataStart; slot + 8 <= dataEnd; slot += 8)
        {
            uintptr_t candidate = 0;

            if (!SafeReadQword(slot, candidate) || candidate < 0x10000)
                continue;

            if (engine.inside(candidate))
                continue;

            uintptr_t vtable = 0;

            if (!SafeReadQword(candidate, vtable) ||
                !engine.inside(vtable) || vtable < engine.base + 0x1000 ||
                vtable >= vtableCeiling)
            {
                continue;
            }

            int32_t signOn = -1;
            int32_t maxClients = -1;

            if (!SafeReadI32(candidate + NET_OFF_SIGNON_STATE, signOn) ||
                signOn < 0 || signOn > 6)
            {
                continue;
            }

            if (!SafeReadI32(candidate + NET_OFF_MAX_CLIENTS, maxClients) ||
                maxClients <= 0 || maxClients > 64)
            {
                continue;
            }

            const uintptr_t rva = slot - engine.base;
            const uintptr_t distance = rva > OLD_RVA ? rva - OLD_RVA : OLD_RVA - rva;

            if (distance < bestDistance)
            {
                bestDistance = distance;
                bestRva = rva;
            }
        }

        return bestRva;
    }

    return 0;
}

static NetworkState ReadNetworkState()
{
    NetworkState state;

    ModuleInfo engine = GetModule("engine2.dll");
    if (!engine.valid()) return state;

    uintptr_t client = 0;
    bool haveClient = false;

    if (g_networkClientRva != 0)
    {
        haveClient = SafeReadQword(engine.base + g_networkClientRva, client) && client >= 0x10000;

        if (!haveClient)
            g_networkClientRva = 0;
    }

    if (!haveClient && g_networkClientRva == 0)
    {
        const uint64_t now = NowMs();

        if (g_networkScanAtMs == 0 || now - g_networkScanAtMs >= 1000)
        {
            g_networkScanAtMs = now;
            g_networkClientRva = FindNetworkGameClientRva(engine);

            if (g_networkClientRva != 0)
            {
                Log("[match] network game client discovered at engine2+0x%llX",
                    static_cast<unsigned long long>(g_networkClientRva));

                haveClient =
                    SafeReadQword(engine.base + g_networkClientRva, client) && client >= 0x10000;
            }
        }
    }

    if (!haveClient || client < 0x10000)
        return state;

    int32_t signOn = 0;
    int32_t maxClients = 0;

    if (!SafeReadI32(client + NET_OFF_SIGNON_STATE, signOn) ||
        !SafeReadI32(client + NET_OFF_MAX_CLIENTS, maxClients))
    {
        return state;
    }

    if (signOn < 0 || signOn > 6 || maxClients < 0 || maxClients > 64)
        return state;

    state.available = true;
    state.signOn = signOn;
    state.maxClients = maxClients;
    state.backgroundMap = false;
    state.backgroundKnown = false;
    return state;
}

static void ObserveGloveState(uintptr_t pawn)
{
    if (!pawn) return;

    static uintptr_t lastPawn = 0;
    static uint8_t lastFlag = 0xFF;
    static uint8_t lastChanged = 0xFF;
    static uint16_t lastDef = 0xFFFF;
    static uint8_t lastInit = 0xFF;
    static uint32_t lastIdHigh = 0xFFFFFFFF;

    const uintptr_t item = pawn + g_off.PAWN_EconGloves;

    uint8_t flag = 0, changed = 0, initialized = 0;
    uint16_t def = 0;
    uint32_t idHigh = 0;

    if (!SafeReadU8(pawn + g_off.PAWN_NeedReapplyGloves, flag) ||
        !SafeReadU8(pawn + g_off.PAWN_EconGlovesChanged, changed) ||
        !SafeReadU16(item + g_off.EIV_ItemDefIndex, def) ||
        !SafeReadU8(item + g_off.EIV_Initialized, initialized) ||
        !SafeReadU32(item + g_off.EIV_ItemIDHigh, idHigh))
        return;

    if (pawn != lastPawn ||
        flag != lastFlag ||
        changed != lastChanged ||
        def != lastDef ||
        initialized != lastInit ||
        idHigh != lastIdHigh)
    {
        DebugLog("[glove-observe] pawn=%p reapply=%u changed=%u "
            "def=%u init=%u idHigh=0x%X",
            (void*)pawn, flag, changed, def, initialized, idHigh);

        lastPawn = pawn;
        lastFlag = flag;
        lastChanged = changed;
        lastDef = def;
        lastInit = initialized;
        lastIdHigh = idHigh;
    }
}

// The stage-7 skin stage (Lootline's SkinChanger::Run). Defined below the
// detour; called from it before the game's own net-update call.
static void RunSkinStage(uint64_t now, bool gloveUpdate);

// ---- FSN detour ----
static void __fastcall FsnDetour(void* pClient, int stage)
{
    // The injection's own clock: the Armory's inventory work is held back from
    // it (ARMORY_SETTLE_AFTER_INJECTION_MS).
    if (g_firstFrameMs == 0)
    {
        g_firstFrameMs = NowMs();
        Log("[armory] first frame-stage call: inventory work held for %llu ms",
            static_cast<unsigned long long>(ARMORY_SETTLE_AFTER_INJECTION_MS));
    }

    // Publishes the Armory slot states for the UI. Throttled internally and
    // cheap when nothing changed.
    ArmoryStatus::Tick();

    // A slot that stops holding the skin the Armory gave it is the exact
    // mid-match revert this pass exists for. Run the pass again right away
    // instead of waiting out the apply interval, so the skin returns on the
    // next frame rather than the next round.
    if (ArmoryStatus::ConsumeDriftRequest())
    {
        static uint64_t lastDriftLogMs = 0;
        const uint64_t driftNow = NowMs();
        if (lastDriftLogMs == 0 || driftNow - lastDriftLogMs >= 5000)
        {
            lastDriftLogMs = driftNow;
            Log("[reconcile] a painted slot lost its item; forcing an apply pass");
        }
        g_lastApplyMs = 0;
    }

    bool gloveUpdate = false;
    static bool g_loggedStages = false;
    if (!g_loggedStages)
    {
        g_loggedStages = true;
        Log("[fsn] first stage call seen");
    }

    // Phase B: restore/swap the player model before the original
    // render-end processing. Do not run this on other stages.
    if (stage == 6)
    {
        GloveModelRefresh::OnRenderEnd(
            reinterpret_cast<void*>(MatchdetectGetPawn()));
    }

    // Match Lootline: run glove state handling every network-update tick
    // while in a match, including when custom gloves are disabled.
    if (stage == 7 && g_matchState == MatchState::IN_MATCH)
    {
        const uintptr_t glovePawn = MatchdetectGetPawn();
        int32_t gloveHp = 0;

        const bool modelWorkHeld = TeamModelWorkHeld(glovePawn, NowMs());

        if (glovePawn > 0x10000 &&
            SafeReadI32(glovePawn + PAWN_OFF_HEALTH, gloveHp))
        {
            // Called while dead too: RunGloves returns on zero health but records
            // the death, which is how the next alive frame is recognised as a
            // respawn (the spawn-time field cannot be used for that here).
            if (!modelWorkHeld)
                RunGloves(glovePawn);

            if (gloveHp > 0 && !modelWorkHeld)
            {
                // A glove re-apply that keeps the same glove definition does not
                // change the pawn's skeleton, so every weapon/HUD model is still
                // valid. Wiping the whole weapon-model cache there rebuilt every
                // gun every few seconds (one session: hundreds of wipes, 1422
                // rebuilds), and each rebuild re-hangs the keychain and repaints
                // the stickers - the flicker and the second charm. Only a real
                // glove or team change needs the invalidate.
                if (GloveAppliedThisTick() && GloveIdentityChangedThisTick())
                    g_gloveUpdatePending = true;

                // Armory agents share the spawn/team transition with gloves: the
                // model is only re-applied when the pawn, team or spawn changes.
                Agents::Run(glovePawn);
                // StatTrak progress: the counter only ever moved for items the
                // game server owns, so an Armory item gets its kills from here.
                StatTrakCounter::Tick(glovePawn);
            }
        }
    }

    // A lineup character's gloves are rebuilt by us (its own update never runs
    // the glove routine) - on the screens outside a match.
    //
    // Menus only now. The lineup builder hangs panorama model panels and asks
    // the animation system for their skeletons, and the 2026-11-25 11:43 crash
    // is exactly that path (animationsystem.dll+0x44871D, read of null+0x18,
    // called from panorama.dll). During a match the lineup screens are not on
    // screen, so their tick has no reason to run inside the round-start and
    // death frames where that crash lands.
    if (stage == 7 && g_matchState != MatchState::IN_MATCH)
        Lineup::FrameTick();

    // Lootline's order, exactly: at FRAME_NET_UPDATE_END the skin changer runs
    // *before* the game's own net-update call, and only the keychain work runs
    // after it (hooks.cpp:1011 `SkinChanger::Run()` ... `original(...)` ...
    // `ProcessPendingKeychains()`). The glove burst and the weapon writes below
    // therefore land on the tick the game is about to sync, not on top of what it
    // has just synced - and the charm pass stays after the original, as the
    // reference has it.
    //
    // The glove/model invalidation signal belongs to this pass: consuming it here
    // means the sweep that follows a glove identity change is the same tick's
    // pass, not the next one.
    if (stage == 7)
    {
        gloveUpdate = g_gloveUpdatePending;
        g_gloveUpdatePending = false;

        if (gloveUpdate)
            InvalidateWeaponModelCache();

        RunSkinStage(NowMs(), gloveUpdate);

        // Phase 7: n1ssan Online. Its own 1 s scan / 250 ms cadence lives inside
        // Tick, so calling it on every stage-7 call costs a check per frame. It
        // does not write any item view yet: it keeps the peer table and the
        // Steam sessions, which the next slice applies from.
        // Phase 7's state only. Its tick calls into CS2's own copy of Steam's
        // networking, and this callback runs in the middle of the client's
        // net-update work - the wrong place to re-enter the networking system.
        // It runs from panorama's frame instead (OnlineMainThreadTick).
        g_onlinePawn.store(MatchdetectGetPawn(), std::memory_order_relaxed);
        g_onlineInMatch.store(g_matchState == MatchState::IN_MATCH,
                              std::memory_order_relaxed);

        if (!NativeApply::RunFrameHooked())
            OnlineMainThreadTick();
    }

    // Preserve exactly one original FrameStageNotify call.
    if (g_origFsn)
    {
        __try
        {
            g_origFsn(pClient, stage);
        }
        __except (1)
        {
        }
    }

    // Lootline's ProcessPendingKeychains: FRAME_NET_UPDATE_END, AFTER the game's
    // own net-update call, so the keychain entities are created / destroyed on
    // top of what CS2 has already done this tick instead of under it. Lootline's
    // order in hooks.cpp is exact: SkinChanger::Run() before the original call,
    // ProcessPendingKeychains() after it.
    //
    // The gun in your hands only (IsActiveWeapon there): a charm made on a
    // holstered gun is not hidden with it and hangs frozen next to the gun you
    // hold. A pending operation on a holstered gun simply waits.
    if (stage == 7 && g_matchState == MatchState::IN_MATCH)
    {
        const uintptr_t charmPawn = MatchdetectGetPawn();
        int32_t charmHp = 0;

        if (charmPawn > 0x10000 &&
            SafeReadI32(charmPawn + PAWN_OFF_HEALTH, charmHp) && charmHp > 0 &&
            !TeamModelWorkHeld(charmPawn, NowMs()))
        {
            uintptr_t weaponServices = 0;
            uint32_t activeHandle = 0;
            uintptr_t activeWeapon = 0;

            if (SafeReadQword(charmPawn + g_off.PAWN_WeaponServices, weaponServices) &&
                weaponServices > 0x10000 &&
                SafeReadU32(weaponServices + g_off.WS_ActiveWeapon, activeHandle) &&
                HandleValid(activeHandle))
                activeWeapon = GetEntityByHandle(activeHandle);

            Charm::ProcessPending(activeWeapon, charmPawn);

            // Lootline's ProcessWorldGuns: the guns of yours that are no longer
            // in your hands keep your skin. Its own 0.5 s scan, bounded per pass.
            ProcessDroppedWeapons(charmPawn);
        }
    }

    InterlockedIncrement(&g_fsnCount);
    g_lastStage = stage;
    if (stage >= 0 && stage < 16) InterlockedIncrement(&g_stageHistogram[stage]);
    if (stage == 5) InterlockedIncrement(&g_stage5Count);

    // Snapshot: only run diagnostic dumps when N1SSAN_DEBUG=1 is set to prevent periodic stutter
    static uint64_t g_lastSnapMs = 0;
    uint64_t now = NowMs();
    if (DebugLogEnabled() && now - g_lastSnapMs >= 15000)
    {
        g_lastSnapMs = now;
        Log("");
        Log("=== SNAPSHOT ===");
        Snapshot();
    }

    if (stage == 6 || stage == 7)
        KnifeAnimation::FrameStage(stage);

}

// ---- stage-7 skin stage ----
//
// Everything the old inline tail of the detour did, unchanged: match state,
// work that is only safe outside a match, and the weapon/knife apply pass. It
// is a function now only so it can be called *before* `g_origFsn` - Lootline's
// order at FRAME_NET_UPDATE_END (hooks.cpp:1011), where the skin changer runs
// before the game's own net-update call and the keychain pass after it.
//
// It is also why the pass no longer lives at render end (stage 6): a
// BuildModernSkin / knife SetModel there landed on the model the current frame
// was drawn from, and both 2026-11-25 crashes (the round-start death screen and
// the animationsystem fault two lines after a knife SetModel) were on that path.
static void RunSkinStage(uint64_t now, bool gloveUpdate)
{
    const RuntimeMode runtimeMode = RuntimeModeState::Current();
    const bool loadoutMode = runtimeMode == RuntimeMode::Loadout;

    // Armory uses a separate generated-ID namespace. On first entry (including
    // an Armory-first launch), remove only stale PlanA Loadout entries. Retry
    // on subsequent frames if SOCache cleanup cannot complete safely.
    static RuntimeMode lastStableMode = RuntimeMode::Unknown;
    if (runtimeMode == RuntimeMode::Armory && lastStableMode != RuntimeMode::Armory)
    {
        if (PlanA::RemoveAllLoadoutItems())
            lastStableMode = RuntimeMode::Armory;
    }
    else if (runtimeMode == RuntimeMode::Loadout &&
             lastStableMode != RuntimeMode::Loadout &&
             !g_targets.empty())
    {
        // The worker has completed Loadout parsing and compatibility checks.
        // Create its managed items now, on the game thread.
        PlanA::ReconcileAllItems();
        lastStableMode = RuntimeMode::Loadout;
    }

    uintptr_t observedPawn = MatchdetectGetPawn();
    if (observedPawn > 0x10000)
        ObserveGloveState(observedPawn);

    // ---- matchdetect pawn resolution ----
    uintptr_t pawn = MatchdetectGetPawn();
    int32_t hp = 0;
    if (pawn) SafeReadI32(pawn + PAWN_OFF_HEALTH, hp);

    const NetworkState network = ReadNetworkState();

    // The local controller exists at the menu too and can still resolve a stale
    // pawn. Its connection state is the authoritative "still in a server" flag:
    // PlayerConnectedState::Connected == 0.
    uintptr_t controller = 0;
    SafeReadQword(CtrlGlobalAddr(GetClientModule()), controller);

    int32_t connectedState = -1;
    bool connectedKnown = false;
    uint8_t pawnIsAlive = 0;
    bool pawnAliveKnown = false;

    if (controller >= 0x10000)
    {
        connectedKnown = SafeReadI32(controller + CTRL_OFF_CONNECTED, connectedState);
        pawnAliveKnown = SafeReadU8(controller + CTRL_OFF_PAWN_ALIVE, pawnIsAlive);
    }

    const bool connectedToServer = !connectedKnown || connectedState == 0;

    // Arm the death window here, ahead of the inventory pass: the frame the kill
    // lands is already a teardown frame. Only a death inside a match counts; the
    // menu has no live pawn either and must not hold the guard on.
    const bool matchDeath =
        pawnAliveKnown && pawnIsAlive == 0 &&
        now - g_lastInMatchMs <= MATCH_DEATH_WINDOW_MS;

    if (matchDeath)
        g_deathSettleUntilMs = now + DEATH_SETTLE_MS;

    static bool g_loggedNetworkState = false;
    if (!g_loggedNetworkState)
    {
        g_loggedNetworkState = true;

        Log("[match] network signOn=%d maxClients=%d backgroundMap=%d connected=%d alive=%d",
            network.signOn, network.maxClients, network.backgroundMap ? 1 : 0,
            connectedKnown ? connectedState : -999,
            pawnAliveKnown ? (int)pawnIsAlive : -1);

        if (!network.available)
            Log("[match] network state unavailable; using pawn heuristic");
        else if (!network.backgroundKnown)
            Log("[match] background-map flag unavailable; match state uses the pawn heuristic");
    }

    bool inMatch;

    if (network.available && network.backgroundKnown)
    {
        // SIGNONSTATE_FULL on a real map is an active match. The main menu's
        // background map also reports full sign-on but sets the background flag.
        inMatch = network.signOn == 6 && !network.backgroundMap;
    }
    else
    {
        inMatch = (pawn > 0x10000 && hp > 0);
    }

    if (!connectedToServer)
        inMatch = false;

    // The main-menu background scene keeps a controller connected to a local
    // background map. Its pawn (when one resolves at all) is not alive; a real
    // match always has a live pawn at the moment a loadout is sent.
    if (pawnAliveKnown && pawnIsAlive == 0)
        inMatch = false;

    g_inActiveMatch.store(inMatch, std::memory_order_relaxed);

    if (inMatch)
        g_lastInMatchMs = now;

    // A respawn is a new round: the game has just re-created the weapons and the
    // viewmodel, so everything is written again without waiting to be held.
    {
        static uint8_t lastAlive = 0;

        if (inMatch && pawnAliveKnown)
        {
            if (pawnIsAlive != 0 && lastAlive == 0)
            {
                // Scheduled, not run here: see SPAWN_REAPPLY_DELAY_MS.
                g_spawnReapplyAtMs = now + SPAWN_REAPPLY_DELAY_MS;
                g_deathSettleUntilMs = now + DEATH_SETTLE_MS;
                Log("[apply-eager] respawn: full sweep scheduled %llu ms after the spawn",
                    static_cast<unsigned long long>(SPAWN_REAPPLY_DELAY_MS));
            }

            lastAlive = pawnIsAlive;
        }
        else if (!inMatch)
        {
            lastAlive = 0;
        }
    }

    // A new pawn means the weapon/HUD entities are new, so the model cache is
    // dropped and the skin goes on right away instead of on the next 250 ms tick.
    //
    // PAWN_SpawnTime is deliberately not part of this any more. On this build it
    // does not hold a spawn time: the log shows nonsense (1.4e34) and, on one
    // unchanged pawn, a value that climbed all match (5.70 -> 1393.03, forty
    // times). Every move dropped the whole cache and rebuilt all ~35 weapons
    // (1422 rebuilds in one session), and each rebuild re-hangs the keychain -
    // the sticker flicker, the second charm and the hitch. Respawn is detected
    // where it is reliable (health 0 -> alive, in the glove runtime), and a view
    // CS2 rebuilt already fails the per-weapon cache compare, so nothing is lost.
    const bool pawnChanged = g_lastModelCachePawn != pawn;

    if (inMatch)
    {
        if (pawnChanged)
        {
            InvalidateWeaponModelCache();
            g_lastModelCachePawn = pawn;
            g_lastApplyMs = 0;

            // A new pawn is a new round: the glove routine's view of the world
            // (last pawn, last team, last health, the reapply byte's owner) is
            // about an entity that is gone, and the attribute manager may still
            // hold a record for the address this pawn now occupies.
            ResetGloves();

            // A new pawn is a new round as well: the sweep waits for the game to
            // finish building what it is building.
            g_spawnReapplyAtMs = now + SPAWN_REAPPLY_DELAY_MS;

            // A new pawn is a new round, a new match or a map load - not a team
            // switch. Forgetting the last team here is what keeps the first
            // frame of the round from being read as "T -> CT" and holding all
            // model work (gloves, agent, weapon materials) for
            // TEAM_SETTLE_MS. That hold is for CS2 swapping the player model
            // mid-round; at a round start it was the CT glove and the knife
            // arriving a few seconds late.
            g_lastTeamNum = -1;

            Log("[apply-cache] pawn reset: pawn=%p", (void*)pawn);
        }
    }
    else if (g_lastModelCachePawn != 0 && !matchDeath)
    {
        InvalidateWeaponModelCache();
        g_lastModelCachePawn = 0;

        // Out of the match: nothing carried over to the next one.
        ResetGloves();

        Log("[apply-cache] left active match pawn");
    }

    // ---- state machine ----
    if (inMatch && g_matchState == MatchState::IDLE)
    {
        g_matchState = MatchState::IN_MATCH;
        g_lastApplyMs = 0;
        g_spawnReapplyAtMs = now + SPAWN_REAPPLY_DELAY_MS;

        // Joined a match: whatever team was seen in the menu or the previous
        // map is not a switch that CS2 has to settle for.
        g_lastTeamNum = -1;
        Log("[match] FOUND pawn=0x%p hp=%d signOn=%d bg=%d connected=%d",
            (void*)pawn, hp, network.signOn, network.backgroundMap ? 1 : 0,
            connectedKnown ? connectedState : -999);
    }
    else if (!inMatch && g_matchState == MatchState::IN_MATCH &&
             now - g_lastInMatchMs >= 2000)
    {
        g_matchState = MatchState::IDLE;
        StatTrakCounter::Reset();
        Log("[match] LOST pawn=0x%p hp=%d", (void*)pawn, hp);
    }

    // ---- home-screen stability ----
    // Any change of the observable menu state is "the client is still doing
    // something": booting, connecting, joining or leaving a match. The Armory's
    // first replacement waits for these to go quiet (ARMORY_MENU_QUIET_MS).
    // Same thread as the gate below, so plain statics are safe here.
    {
        int64_t key = (int64_t)network.signOn;
        key = key * 31 + (network.available ? 1 : 0);
        key = key * 31 + (network.backgroundMap ? 1 : 0);
        key = key * 31 + (connectedKnown ? connectedState : -999);
        key = key * 31 + (pawn > 0x10000 ? 1 : 0);
        key = key * 31 + (pawnAliveKnown ? (int)pawnIsAlive : -1);
        key = key * 31 + (g_matchState == MatchState::IN_MATCH ? 1 : 0);
        if (key != g_lastBootKey)
        {
            g_lastBootKey = key;
            g_lastBootActivityMs = now;
        }
    }

    // Auto accept is finished here: the green-button watch only raises a flag
    // from the render thread, and this is the game thread the accept native
    // belongs to. An atomic check when nothing is pending, so it costs nothing.
    AutoAccept::Tick();
    // ---- runtime loadout adoption (profile switching without reinjection) ----
    if (HasStagedLoadout() && loadoutMode)
    {
        if (g_matchState == MatchState::IN_MATCH)
        {
            static uint64_t lastLoadoutDeferMs = 0;
            if (now - lastLoadoutDeferMs >= 10000)
            {
                lastLoadoutDeferMs = now;
                Log("[loadout] runtime change deferred: active match (signOn=%d bg=%d connected=%d)",
                    network.signOn, network.backgroundMap ? 1 : 0,
                    connectedKnown ? connectedState : -999);
            }
        }
        else if (AdoptStagedLoadout())
        {
            PlanA::ReconcileAllItems();
        }
    }

    // Observe native charm entities against the currently active weapon.
    // Resolve the weapon from the pawn's weapon services so global charm
    // entities belonging to other players/weapons are not mistaken as dupes.
    if (runtimeMode == RuntimeMode::Armory)
    {
        // Observation only, and it walks every entity slot in the game:
        // roughly thirty-two thousand reads every five seconds, which showed
        // up as a stutter. Kept behind N1SSAN_DEBUG instead of the frame path.
        static uint64_t lastCharmScanMs = 0;
        if (DebugLogEnabled() && now - lastCharmScanMs >= 5000)
        {
            lastCharmScanMs = now;

            uintptr_t activeWeapon = 0;
            uintptr_t weaponServices = 0;
            uint32_t activeWeaponHandle = 0;

            if (pawn > 0x10000 &&
                SafeReadQword(pawn + g_off.PAWN_WeaponServices, weaponServices) &&
                weaponServices > 0x10000 &&
                SafeReadU32(weaponServices + g_off.WS_ActiveWeapon, activeWeaponHandle) &&
                HandleValid(activeWeaponHandle))
            {
                activeWeapon = GetEntityByHandle(activeWeaponHandle);
            }

            DebugLog("[charm-entity] active weapon handle=0x%08X entity=%p",
                activeWeaponHandle, (void*)activeWeapon);
            LogWorldKeychainEntities(activeWeapon);
        }
    }

    // Armory inventory writes and attachment observation remain restricted to
    // the non-match window. CS2's native inventory UI is authoritative for
    // applying stickers and charms; the Bridge persists the observed result.
    // Death and the first seconds after the respawn: no item creation, no
    // native equipping, no attachment readback. This is the work that was
    // running in the last ten seconds of the session that ended without an
    // exception, right after the pawn died.
    const bool deathSettling = now < g_deathSettleUntilMs;

    // In a match, dead: `inMatch` is false the moment the pawn dies (the network
    // heuristic requires a live pawn), but the session is still the one the
    // state machine calls IN_MATCH. Work that is only safe outside a match must
    // not treat the death camera as "outside a match".
    const bool deadButStillInMatch =
        !inMatch && g_matchState == MatchState::IN_MATCH &&
        pawnAliveKnown && pawnIsAlive == 0 && pawn > 0x10000;

    // A queued sticker or charm apply was built from an item view read before
    // the death and would run on panorama's frame while CS2 tears the round
    // down. Held here, resumed by the same call with false.
    NativeApply::SetLoadoutQuiet(deadButStillInMatch);

    {
        static bool loggedDeathGuard = false;

        if (deathSettling && !loggedDeathGuard)
        {
            loggedDeathGuard = true;
            Log("[death-guard] inventory and loadout work paused until the pawn is back");
        }
        else if (!deathSettling)
        {
            loggedDeathGuard = false;
        }
    }

    // The Armory's own inventory work no longer runs from here. Lootline keeps
    // FrameStageNotify for entity writes and does every inventory job in
    // `Unboxer::GameTick()`, on panorama's frame (hooks.cpp:656-664). Creating
    // items from inside this callback means changing the shared object cache
    // while the client is in the middle of its own net-update work: the
    // 2026-11-28 20:17 session created 190 items in that window and CS2's
    // networking code faulted a few seconds later.
    // `settled` proves the client has been up; the quiet window proves it has
    // stopped doing things. Both must hold before the first replacement may
    // touch the inventory - the max wait releases a build that never goes quiet.
    const bool settled =
        g_firstFrameMs != 0 &&
        now - g_firstFrameMs >= ARMORY_SETTLE_AFTER_INJECTION_MS;
    // A network state that cannot be read is not evidence of a quiet menu: the
    // constant "unavailable" key used to satisfy the quiet window at the 20 s
    // mark and released the first inventory pass into a still-connecting Game
    // Coordinator (networksystem.dll+0x4C5B4). Only the max-wait fallback may
    // open the gate while the state is unknown.
    const bool bootQuiet =
        network.available &&
        g_lastBootActivityMs != 0 &&
        now - g_lastBootActivityMs >= ARMORY_MENU_QUIET_MS;
    const bool bootMaxWait =
        g_firstFrameMs != 0 &&
        now - g_firstFrameMs >= ARMORY_BOOT_MAX_WAIT_MS;

    g_armoryWorkAllowed.store(
        !inMatch && !deadButStillInMatch && !deathSettling && settled &&
            (bootQuiet || bootMaxWait) &&
            runtimeMode == RuntimeMode::Armory &&
            FeatureFlags::Enabled(FeatureFlags::Module::Inventory),
        std::memory_order_relaxed);

    if (settled && bootQuiet && !bootMaxWait)
    {
        static bool loggedSettled = false;

        if (!loggedSettled)
        {
            loggedSettled = true;
            Log("[armory-inventory] home screen quiet for %llu ms after the menu state last changed: the inventory pass may run",
                static_cast<unsigned long long>(now - g_lastBootActivityMs));
        }
    }
    else if (settled && bootMaxWait)
    {
        static bool loggedBootFallback = false;

        if (!loggedBootFallback)
        {
            loggedBootFallback = true;
            Log("[armory-inventory] menu state did not go quiet within %llu ms; releasing the inventory pass anyway",
                static_cast<unsigned long long>(ARMORY_BOOT_MAX_WAIT_MS));
        }
    }

    // What is left here is the tool hook's own maintenance, and it is also what
    // installs the panorama frame hook: without it nothing would ever run the
    // tick below. Once a second, as before.
    {
        // Same window it had before this split: the menus, never around a death
        // and never in a match.
        static uint64_t lastNativeApplyTickMs = 0;

        const bool menuWindow =
            !inMatch && !deadButStillInMatch && !deathSettling &&
            runtimeMode == RuntimeMode::Armory;

        if (menuWindow && now - lastNativeApplyTickMs >= 1000)
        {
            lastNativeApplyTickMs = now;
            NativeApply::Tick();
        }
    }

    // Lootline's fallback (hooks.cpp:808: `!TryInstallUiRunFrame()`): until
    // panorama's frame is hooked, the work runs from here instead, so a broken
    // signature never stalls the inventory for a whole session.
    if (!NativeApply::RunFrameHooked())
        ArmoryMainThreadTick();

    // Keep the sources isolated while allowing Armory's currently equipped
    // native inventory item to pass through the same entity apply pipeline.
    if (runtimeMode != RuntimeMode::Loadout &&
        runtimeMode != RuntimeMode::Armory)
        return;

    if (loadoutMode && (!g_enabled || g_targets.empty()))
        return;

    // Fail closed: the schema named fields but not the econ ones the writes
    // land on, so the constants describe a different build. Doing nothing keeps
    // the real skins intact and leaves a readable reason in the log.
    if (runtimeMode == RuntimeMode::Armory && !CoreOffsetsTrusted())
    {
        static bool loggedUntrusted = false;
        if (!loggedUntrusted)
        {
            loggedUntrusted = true;
            Log("[armory-apply] disabled: core econ offsets unresolved on this build");
        }
        return;
    }

    if (runtimeMode == RuntimeMode::Armory &&
        !ArmoryInventory::HasItems())
        return;

    if (g_matchState == MatchState::IDLE)
    {
        if (now - g_lastDetectLogMs >= 10000)
        {
            g_lastDetectLogMs = now;
            Log("[detect] pawn=0x%p hp=%d signOn=%d bg=%d",
                (void*)pawn, hp, network.signOn, network.backgroundMap ? 1 : 0);
        }
        return;
    }

    // A dead pawn is normal at every round end and through the match-end
    // screen, and those screens still render the weapons. While the match is
    // still considered active, keep the apply pass running so the entities and
    // their models keep the fake skins instead of reverting to the real ones.
    // (deadButStillInMatch is decided above, before the inventory work.)

    // Death tears the pawn's weapons, their keychain entities and the viewmodel
    // down. Charm upkeep calls CS2's own entity creator and remover, and doing
    // that on entities that are being destroyed is what the client did not
    // survive. While the pawn is dead the charm is left exactly as it is; the
    // first live pass after the respawn starts every gun over.
    // The settle window that a death and a respawn arm is deliberately NOT part
    // of this any more. It was added when the charm work itself was unsafe (it
    // removed entities from inside the entity-list walk); Lootline does its
    // keychain work 0.6 s after a spawn with the safe order below, and the
    // settle window only kept every charm off the gun for the first five
    // seconds of a round.
    Charm::SetPaused(deadButStillInMatch || !inMatch);

    // The state machine keeps IN_MATCH for a short grace period after the
    // network reports the session ended; do not run the apply pass on a pawn
    // that may already be gone.
    if (!inMatch && !deadButStillInMatch)
        return;

    // A team switch re-creates the player model, the gloves and the viewmodel at
    // once. The 20:56 session (v4.6) ended two frames after the switch to T, on
    // the pass that followed the glove change wiping the weapon cache. The pass
    // is held for TEAM_SETTLE_MS so CS2 finishes its own swap first; the team
    // intro is on screen, so nothing that matters is skipped.
    if (TeamModelWorkHeld(pawn, now))
        return;

    // The hold is over, but stage 7 - the pass that dresses the new team's
    // gloves - runs after this stage-6 pass. Writing the weapons now builds every
    // material on a cache the glove identity change invalidates on the next
    // frame; the log of a switch shows exactly that: the knife painted, the
    // gloves applied, the cache dropped, everything rebuilt again. This one pass
    // is spent letting the gloves land. The next pass arms the eager sweep, which
    // writes the knife before the budgeted list, and each weapon builds once.
    if (g_teamSettlePending)
    {
        g_teamSettlePending = false;
        g_eagerUntilMs = now + EAGER_WINDOW_MS;

        Log("[team-switch] settle window over: eager sweep once the new gloves land");

        return;
    }

    // A dead pawn used to cost a full pass over every weapon on the exact frame
    // CS2 tears the round down: weapon entities, the HUD viewmodel and the glove
    // request are all being replaced at once, so every read in the pass landed
    // on state that was still changing - the half-second freeze the moment the
    // player is killed. Only those teardown frames are skipped now: the death
    // camera re-creates the viewmodel, and skipping it entirely left that copy on
    // the default skin.
    const bool pawnDead = pawnAliveKnown && pawnIsAlive == 0;

    if (pawnDead)
    {
        if (g_deadSinceMs == 0)
        {
            g_deadSinceMs = now;

            // Death tears the round down: drop the pending sweep instead of
            // spending it on weapons that are being destroyed, and leave a line
            // so a crash report shows the pass was in its dead state.
            g_eagerUntilMs = 0;
            g_spawnReapplyAtMs = 0;

            Log("[death] pawn died - pass falls back to the held weapon");
        }

        if (now - g_deadSinceMs < APPLY_DEAD_QUIET_MS)
            return;
    }
    else
    {
        g_deadSinceMs = 0;
    }

    // ---- IN_MATCH: Phase C apply cadence ----
    // An eager window runs on every frame the game calls us; while dead the pass
    // runs slowly, because nothing on the death camera is in a hurry.
    // The scheduled post-spawn sweep, 600 ms after the spawn: the round's
    // weapons exist by then, and nothing is written in the frame that made them.
    if (g_spawnReapplyAtMs != 0 && now >= g_spawnReapplyAtMs)
    {
        g_spawnReapplyAtMs = 0;
        g_eagerUntilMs = now + EAGER_WINDOW_MS;
        g_lastApplyMs = 0;

        // The pawn is the same entity it was before the death, but CS2 rebuilt
        // the round's models and the viewmodel. The material cache still says
        // "built", so the sweep would write nothing and the gun would keep CS2's
        // own material until it was bought again - the "skin only shows after a
        // re-buy" report. Dropping the cache makes the sweep rebuild every
        // material against the models that exist now.
        InvalidateWeaponModelCache();

        Log("[apply-eager] spawn reapply: full sweep for the new round (model cache dropped)");
    }

    // The apply pass is the "skins" subsystem: off means the guns keep what
    // CS2 gave them this round, which is the cheapest way to bisect a crash.
    if (!FeatureFlags::Enabled(FeatureFlags::Module::Skins))
    {
        static bool loggedSkinsOff = false;

        if (!loggedSkinsOff)
        {
            loggedSkinsOff = true;
            Log("[apply] skins are off in n1ssan-modules.json - the apply pass does not run");
        }

        return;
    }

    const bool eager = !pawnDead && now < g_eagerUntilMs;

    uint64_t applyIntervalMs = SKIN_APPLY_INTERVAL_MS;

    if (pawnAliveKnown && pawnIsAlive == 0)
        applyIntervalMs = SKIN_APPLY_DEAD_INTERVAL_MS;
    else if (eager)
        applyIntervalMs = SKIN_APPLY_EAGER_INTERVAL_MS;

    if (g_lastApplyMs != 0 &&
        now - g_lastApplyMs < applyIntervalMs)
    {
        return;
    }

    g_lastApplyMs = now;
    ClearApplyBuildFault();
    DebugLog("[apply] tick pawn=0x%p", (void*)pawn);

    // The FPS counter attributes a long frame to whatever label is set here.
    SetActivity("apply pass");
    SetEagerApply(eager);

    if (eager)
    {
        static uint64_t lastEagerLogMs = 0;

        if (now - lastEagerLogMs >= EAGER_WINDOW_MS)
        {
            lastEagerLogMs = now;

            Log("[apply-eager] full sweep: every equipped weapon written (pass budget %llu ms, no build window)",
                static_cast<unsigned long long>(APPLY_PASS_BUDGET_EAGER_MS));
        }
    }

    // ---- m_pWeaponServices ----
    uintptr_t ws = 0;
    if (!SafeReadQword(pawn + g_off.PAWN_WeaponServices, ws) || ws < 0x10000) {
        Log("[apply] ws null");
        return;
    }

    // ---- m_hMyWeapons ----
    // The field is resolved by name: the member this build keeps the list at is
    // not guaranteed to be 0x48, and reading handles out of the wrong member is
    // how a foreign weapon entered the pass - GetEntityByHandle resolves any
    // handle it is given, including another player's gun. The old constant stays
    // as the fallback, and a list whose count or data pointer cannot be a real
    // vector is ignored instead of walked.
    const uintptr_t myWeaponsOffset = g_off.WS_MyWeapons
        ? g_off.WS_MyWeapons
        : FB_WS_MyWeapons;

    // The vector is { int32 m_size; T* m_elements; }: the count comes first and
    // the element pointer sits eight bytes in. Reading it the other way round is
    // what every previous build did, and it is why the log was full of
    // "weapon list looks wrong (count=857719008 data=0x2)": those 857 million and
    // 1.2 billion "counts" are the low halves of heap pointers, and those 1..7
    // "pointers" are the real weapon counts. The list was never wrong - it was
    // read backwards, so the owned-weapon loop never ran once and only the held
    // weapon was ever written.
    int32_t wCount = 0;
    uintptr_t wData = 0;
    SafeReadI32(ws + myWeaponsOffset, wCount);
    SafeReadQword(ws + myWeaponsOffset + 0x08, wData);

    if (wCount < 0 || wCount > 64 || (wCount > 0 && wData < 0x10000))
    {
        static uint64_t lastBadListMs = 0;
        if (now - lastBadListMs >= 5000)
        {
            lastBadListMs = now;
            Log("[apply] weapon list looks wrong (offset=0x%llX count=%d data=0x%p); skipping it",
                static_cast<unsigned long long>(myWeaponsOffset), wCount, (void*)wData);
        }

        wCount = 0;
    }

    static bool g_loggedWeapons = false;
    if (!g_loggedWeapons) {
        g_loggedWeapons = true;
        DebugLog("[apply] wData=0x%p count=%d", (void*)wData, wCount);
    }

    // ---- m_hActiveWeapon — CHandle at +0x60 ----
    uint32_t activeHandle = 0;
    SafeReadU32(ws + 0x60, activeHandle);

    static bool g_loggedActive = false;
    if (!g_loggedActive) {
        g_loggedActive = true;
        DebugLog("[apply] activeHandle=0x%08X", activeHandle);
    }

    // A buy introduces up to ten weapons at once and one pass used to walk -
    // and rebuild - every one of them on a single frame: that is the freeze
    // when a loadout arrives, and the stutter when the active weapon changes.
    // The pass now has a wall-clock budget. The active weapon always runs (it
    // is what the player is holding); the rest finish on the next pass, at most
    // one apply interval later.
    constexpr uint64_t APPLY_PASS_BUDGET_MS = 6;
    const uint64_t passStartMs = NowMs();
    int deferredWeapons = 0;

    // Preserve the existing weapon and knife processing pass.
    bool didUpdate = false;

    if (HandleValid(activeHandle))
    {
        uintptr_t active = GetEntityByHandle(activeHandle);

        if (active)
        {
            DebugLog("[apply] active 0x%p", (void*)active);

            __try
            {
                if (ProcessWeapon(active, pawn))
                    didUpdate = true;
            }
            __except (1)
            {
                Log("[apply] exception active");
            }
        }
    }

    // While dead, CS2 is destroying the weapon entities and the viewmodel: a
    // walk over every handle in m_hMyWeapons there processed guns that were
    // being torn down, and the log of the death crash ends inside exactly that
    // walk. The death camera only needs the weapon the pawn is holding, which
    // is written above; the owned weapons come back on the respawn sweep.
    if (wCount > 0 && wCount <= 32 && wData >= 0x10000 && !pawnDead)
    {
        // The list resumes where the last pass stopped instead of starting at
        // index 0 again. The active weapon is always processed first above, so
        // starting the loop at the top every pass meant the first guns took the
        // whole budget and the rest - the knife above all - were deferred on
        // every single pass. That is why a skin only appeared once its weapon was
        // switched to, icon included.
        static int32_t nextCursor = 0;

        if (nextCursor < 0 || nextCursor >= wCount)
            nextCursor = 0;

        const uint64_t budgetMs =
            eager ? APPLY_PASS_BUDGET_EAGER_MS : APPLY_PASS_BUDGET_MS;

        // Round start: the knife first.
        //
        // The cursor below spreads a sweep over several passes and the knife is
        // one weapon among them, so a fresh loadout left it behind the rifles and
        // the default knife stayed in the hands for about a second ("the knife
        // takes a second to render when the match starts"). During the eager
        // window the knife is written before the budgeted sweep: it is one model
        // swap and one material, and it is the weapon the round starts with.
        if (eager)
        {
            for (int32_t i = 0; i < wCount; ++i)
            {
                uint32_t h = 0;

                if (!SafeReadU32(wData + i * 4, h) ||
                    !HandleValid(h) ||
                    h == activeHandle)
                    continue;

                const uintptr_t weapon = GetEntityByHandle(h);

                if (!weapon)
                    continue;

                const uintptr_t view = GetWeaponItem(weapon);
                uint16_t knifeDef = 0;

                if (!view ||
                    !SafeReadU16(view + g_off.EIV_ItemDefIndex, knifeDef) ||
                    !IsKnifeDefinition(knifeDef))
                    continue;

                __try
                {
                    if (ProcessWeapon(weapon, pawn))
                        didUpdate = true;
                }
                __except (1)
                {
                    Log("[apply] exception eager knife");
                }

                break;
            }
        }

        bool stoppedEarly = false;

        for (int32_t n = 0; n < wCount; ++n)
        {
            const int32_t i = (nextCursor + n) % wCount;

            if (NowMs() - passStartMs >= budgetMs)
            {
                deferredWeapons = wCount - n;
                nextCursor = i;
                stoppedEarly = true;
                break;
            }

            uint32_t h = 0;

            if (!SafeReadU32(wData + i * 4, h) ||
                !HandleValid(h))
                continue;

            if (h == activeHandle)
                continue;

            uintptr_t weapon = GetEntityByHandle(h);

            if (!weapon)
                continue;

            DebugLog("[apply] owned 0x%p (h=0x%08X)",
                (void*)weapon, h);

            __try
            {
                if (ProcessWeapon(weapon, pawn))
                    didUpdate = true;
            }
            __except (1)
            {
                Log("[apply] exception owned");
            }
        }

        if (!stoppedEarly)
            nextCursor = 0;
    }

    DebugLog("[apply-diagnostic] weaponChanged=%d gloveUpdate=%d regenAvailable=%d",
        (int)didUpdate,
        (int)gloveUpdate,
        (int)(pRegenerateSkins != nullptr));

    if (deferredWeapons > 0)
    {
        static uint64_t lastDeferLogMs = 0;

        if (now - lastDeferLogMs >= 5000)
        {
            lastDeferLogMs = now;
            Log("[apply-budget] pass budget reached; %d weapon(s) wait for the next pass",
                deferredWeapons);
        }
    }

    // Lootline calls the game's own regenerate pass after any update
    // (skinchanger.cpp:1508: `if (didUpdate) SkinApplication::RegenerateSkins();`)
    // and its skins hold. This runtime had removed the call because a pass that
    // ran it every frame measured 1.3-1.5 s; that measurement was of a per-frame
    // call, not of one per apply.
    //
    // It is what makes the material survive: BuildModernSkin builds the composite
    // for the model this pass, and CS2 replaces it again from the item it synced
    // when its own data update lands. RegenerateSkins is CS2 rebuilding the
    // weapon materials from the fallback paint fields we wrote - the same values
    // - so the fake skin is what its next rebuild produces. Without it the gun
    // holds the fake material only until the game's next update, which is the
    // "renders one time in ten" report.
    //
    // Only when this pass actually wrote a weapon (`didUpdate` is
    // ApplyWeaponSkin's identityChanged) and never on top of a half-built
    // material (ApplyBuildFaulted), which is what faulted during a match start.
    // Throttled to one call a second so a gun that keeps losing its item cannot
    // put the pass on the render thread every frame.
    // Never while the round is being torn down: RegenerateSkins walks every econ
    // entity in the level, and after a death those are exactly the entities CS2
    // is destroying. The respawn sweep writes the guns again and the next live
    // pass regenerates them.
    if (didUpdate && pRegenerateSkins && !ApplyBuildFaulted() &&
        !pawnDead && !deadButStillInMatch && NowMs() >= g_deathSettleUntilMs)
    {
        static uint64_t lastRegenerateMs = 0;

        if (lastRegenerateMs == 0 || now - lastRegenerateMs >= 1000)
        {
            lastRegenerateMs = now;

            const uint64_t regenStartMs = NowMs();
            bool regenFaulted = false;

            SetActivity("regenerate skins");

            __try
            {
                pRegenerateSkins();
            }
            __except (1)
            {
                regenFaulted = true;
            }

            const uint64_t regenMs = NowMs() - regenStartMs;

            if (regenFaulted)
            {
                Log("[apply-regen] RegenerateSkins faulted; the next pass builds again");
            }
            else if (regenMs >= 20)
            {
                Log("[perf] RegenerateSkins took %llu ms (weapons=%d)",
                    static_cast<unsigned long long>(regenMs), wCount);
            }

            SetActivity("apply pass");
        }
    }

    // Turns the next "the game hitched when a round started" report into a
    // number: what the pass cost, and how much of it the weapon writes were.
    {
        const uint64_t totalMs = NowMs() - passStartMs;

        if (totalMs >= 12)
        {
            static uint64_t lastSlowPassLogMs = 0;

            if (now - lastSlowPassLogMs >= 2000)
            {
                lastSlowPassLogMs = now;
                Log("[perf] apply pass took %llu ms (weapons=%d deferred=%d changed=%d)",
                    static_cast<unsigned long long>(totalMs), wCount, deferredWeapons,
                    didUpdate ? 1 : 0);
            }
        }
    }

    // ---- what opens the next eager window ----
    // A new round re-issues the loadout, so the weapon list comes back new and
    // every weapon in it is unwritten: that is the round-start sweep, and it is
    // the only thing this has to detect. The handles are hashed rather than the
    // count alone, so a buy or a pickup counts too.
    //
    // Deliberately not triggers: a pass that ran out of budget, and the active
    // weapon changing. Both recur for the whole of a live round - one deferred
    // weapon whose material build is expensive keeps `deferredWeapons` above zero
    // on every pass, and switching guns happens constantly - and each window is
    // 4 s of 40 ms passes. Either one would hold the pass in eager mode through
    // the round it was meant to accelerate. The rotating cursor already carries
    // whatever the window leaves behind, at the normal cadence.
    {
        static uint64_t lastListHash = 0;

        uint64_t hash = 1469598103934665603ull;

        for (int32_t i = 0; i < wCount; ++i)
        {
            uint32_t h = 0;

            if (SafeReadU32(wData + i * 4, h))
            {
                hash ^= h;
                hash *= 1099511628211ull;
            }
        }

        if (wCount > 0 && hash != lastListHash)
        {
            // A weapon list that changed because the pawn died is not a new
            // round: arming the sweep there is what ran the pass over the
            // teardown. The respawn arms it again.
            if (!eager && !pawnDead)
            {
                g_eagerUntilMs = now + EAGER_WINDOW_MS;

                Log("[apply-eager] weapon list changed: full sweep (weapons=%d)", wCount);
            }

            lastListHash = hash;
        }
    }

    // The pass is over: a frame that runs long from here on is not ours.
    SetEagerApply(false);
    SetActivity("idle");
}

// ---- matchdetect InstallFsnHook (verbatim — vtable overwrite) ----
bool InstallFSNHook()
{
    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) { Log("[fsn] client.dll missing"); return false; }

    auto createIface = reinterpret_cast<void* (*)(const char*, int*)>(
        GetProcAddress(hClient, "CreateInterface"));
    if (!createIface) { Log("[fsn] CreateInterface missing"); return false; }

    void* pClient = nullptr;
    __try { pClient = createIface("Source2Client002", nullptr); }
    __except (1) { pClient = nullptr; }
    if (!pClient) { Log("[fsn] Source2Client002 not found"); return false; }

    uintptr_t vt = 0;
    if (!SafeReadQword((uintptr_t)pClient, vt) || !vt) { Log("[fsn] no vtable"); return false; }

    uintptr_t fn = 0;
    if (!SafeReadQword(vt + (size_t)VT_SOURCE2CLIENT_FSN * 8, fn)) { Log("[fsn] slot read failed"); return false; }

    ModuleInfo client = GetClientModule();
    if (!client.valid() || !client.inside(fn)) { Log("[fsn] slot not in client.dll"); return false; }

    Log("[fsn] pClient=0x%p vtable=0x%p fn=0x%p slot=%d",
        pClient, (void*)vt, (void*)fn, VT_SOURCE2CLIENT_FSN);

    g_origFsn = (Fsn_t)fn;

    DWORD oldProt = 0;
    if (!VirtualProtect((void*)(vt + VT_SOURCE2CLIENT_FSN * 8), sizeof(void*), PAGE_READWRITE, &oldProt))
    {
        Log("[fsn] VirtualProtect failed");
        return false;
    }
    *(void**)(vt + VT_SOURCE2CLIENT_FSN * 8) = (void*)&FsnDetour;
    VirtualProtect((void*)(vt + VT_SOURCE2CLIENT_FSN * 8), sizeof(void*), oldProt, &oldProt);

    g_hookTarget = vt + VT_SOURCE2CLIENT_FSN * 8;
    Log("[fsn] hooked (vtable overwrite)");
    return true;
}

// ---- the Armory's main-thread work: panorama's frame, not a frame stage ----
//
// Lootline runs every inventory job from `Unboxer::GameTick()`, called on
// panorama's `CUIEngine::RunFrame` (hooks.cpp:656), and keeps FrameStageNotify
// for entity writes only (hooks.cpp:748). Same order here.
void ArmoryMainThreadTick()
{
    if (!g_armoryWorkAllowed.load(std::memory_order_relaxed))
        return;

    static uint64_t lastArmoryPassMs = 0;
    const uint64_t now = NowMs();

    if (lastArmoryPassMs != 0 && now - lastArmoryPassMs < 1000)
        return;

    lastArmoryPassMs = now;

    // Lootline's gate: GameTick returns until GameInv::InventoryReady()
    // (unboxer.cpp:6572) - the shared object cache has no economy item type
    // cache yet, so nothing is created and nothing is read.
    if (!LootSOCache::InventoryReady())
        return;

    // A pass the Launcher asked for (tools\\run-selftest.ps1 drops the request
    // file): proves the pipeline in the running client instead of in a report.
    SelfTest::Tick();

    if (ArmoryInventory::HasPending())
        ArmoryInventory::AdoptPending();

    NativeEquipment::Tick();
    Attachments::ObserveAndPersist();
    Tools::Tick();
}

// Phase 7 on the same thread: its tick drives CS2's copy of Steam's networking,
// which must not be entered from inside the client's net-update callback.
void OnlineMainThreadTick()
{
    static bool wasInMatch = false;
    const bool inMatch = g_onlineInMatch.load(std::memory_order_relaxed);

    // Fully idle at the main menu: no tick, no feature-file read and no
    // status-file write before a match starts. Outside a match the module only
    // closes what the last match opened.
    if (!inMatch)
    {
        if (wasInMatch)
        {
            wasInMatch = false;
            Online::EndMatch();
        }

        return;
    }

    wasInMatch = true;

    if (!Online::Enabled() || !FeatureFlags::Enabled(FeatureFlags::Module::Online))
        return;

    __try
    {
        Online::Tick(g_onlinePawn.load(std::memory_order_relaxed), true);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        static uint64_t lastOnlineFaultMs = 0;
        const uint64_t faultNow = NowMs();

        if (faultNow - lastOnlineFaultMs >= 5000)
        {
            lastOnlineFaultMs = faultNow;
            Log("[online] tick faulted; the next frame retries");
        }
    }
}
