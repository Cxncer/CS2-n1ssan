#pragma once

#include <string>

// Per-subsystem kill switches, and the automatic safe mode.
//
// A beta cannot ask a user to bisect a crash, so every subsystem can be turned
// off from one file the Launcher owns:
//
//   %LOCALAPPDATA%\n1ssan\configs\n1ssan-modules.json
//
//   {"inventory":true,"online":true,"gloves":true,"agents":true,
//    "skins":true,"spray":true,"safeMode":false}
//
// A key that is absent, or a file that cannot be read, means "on": a missing
// file must never silently empty someone's inventory. `safeMode` is the
// exception - it turns itself on when the previous session ended without
// clearing its marker (a crash, or a forced kill) *and* the crash trap recorded
// the fatal fault in this DLL or at an address no module owns. A crash with no
// fault record at all is not attributed to this DLL, and neither is a fault
// inside a game module or a sibling n1ssan component: those leave the
// subsystems on. Only an explicit `"safeMode": false` overrides the decision. Safe mode switches off everything that
// writes to CS2's inventory, equipment or entities, and leaves the overlay and
// auto-accept running, so a broken build still boots and still reports.
namespace FeatureFlags
{
    enum class Module
    {
        Inventory,   // SOCache writes: creating, removing, syncing items
        Online,      // Phase 7 peer skin exchange
        Gloves,      // the native glove slot
        Agents,      // the native agent slot
        Skins,       // the in-match weapon / knife apply pass
        Spray,       // local graffiti decals
    };

    // Reads the file and decides the safe mode. Called once, before any hook is
    // installed, with the directory that holds the Bridge's configs (trailing
    // separator included). Safe to call when the directory is empty.
    void Load(const std::string& configDirectory);

    bool Enabled(Module module);
    bool SafeMode();

    // "inventory=on,online=off,..." for every module, in enum order.
    const char* Summary();

    // The modules that are off, comma separated; "none" when all are on.
    const char* DisabledList();

    const char* ModuleName(Module module);
}
