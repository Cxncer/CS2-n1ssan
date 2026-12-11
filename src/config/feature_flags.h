#pragma once

#include <string>

// Per-subsystem kill switches.
//
// Every subsystem can be turned off from one file the Launcher owns:
//
//   %LOCALAPPDATA%\n1ssan\configs\n1ssan-modules.json
//
//   {"inventory":true,"online":true,"gloves":true,"agents":true,
//    "skins":true,"spray":true}
//
// A key that is absent, or a file that cannot be read, means "on": a missing
// file must never silently empty someone's inventory. Nothing here decides
// anything on its own - a previous crash never switches a subsystem off. It
// used to: an unattributed death turned every writing subsystem off for the next
// session, which cost a clean start its skins for a crash this DLL could not
// blame itself for.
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

    // Reads the file. Called once, before any hook is installed, with the
    // directory that holds the Bridge's configs (trailing separator included).
    // Safe to call when the directory is empty.
    void Load(const std::string& configDirectory);

    bool Enabled(Module module);

    // "inventory=on,online=off,..." for every module, in enum order.
    const char* Summary();

    // The modules that are off, comma separated; "none" when all are on.
    const char* DisabledList();

    const char* ModuleName(Module module);
}
