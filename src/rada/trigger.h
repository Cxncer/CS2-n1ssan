// n1ssan-dll / src/rada/trigger.h
//
// The whole Rada surface inside n1ssan-dll.dll: read one switch file, load or
// unload the radar module, and report. No observation code lives here - see
// rada_interface.h for what crosses the boundary.

#pragma once

#include <string>

namespace Rada
{
    // bridgeDirectory: %LOCALAPPDATA%\n1ssan\configs (trailing separator included,
    // as every other caller in this DLL passes it). componentPath: full path to
    // n1ssan-radar.dll beside the loaded n1ssan-dll.dll.
    //
    // Starts a watcher only; it never loads anything by itself. Returns false when
    // the worker thread could not be created, which is reported and otherwise
    // ignored: Rada missing must not cost the player their session.
    bool Initialize(const std::string& bridgeDirectory, const std::string& componentPath);

    // Stops the watcher and unloads the module if one is loaded. Called from the
    // DLL's teardown path.
    void Shutdown();
}
