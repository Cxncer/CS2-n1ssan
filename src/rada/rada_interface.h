// n1ssan-dll / src/rada/rada_interface.h
//
// The single contract between n1ssan-dll.dll and n1ssan-radar.dll, included by
// both projects (n1ssan-radar's include path covers ..\CS2-n1ssan\src). One
// definition on purpose: a changed field must break one compile, not become a
// runtime mismatch between two hand-written copies.
//
// n1ssan-dll.dll carries none of Rada's observation code. It loads the radar
// module into the game process when - and only when - an authenticated Bridge
// session has asked for it, then calls one function through this contract.

#pragma once

#include <windows.h>

#include <cstdint>

namespace RadaInterface
{
    struct Request
    {
        // Sizeof of this struct, so a host and a module built from different
        // revisions refuse each other instead of reading past their own fields.
        uint32_t size;

        // The game process to observe. Passed in rather than searched for: the
        // prototype picked "the first cs2.exe", which with several clients up can
        // attach to a player's client - wrong data and a fair-play fault at once.
        uint32_t processId;

        // The token the Bridge issued when it wrote n1ssan-rada.json. Rada echoes
        // it into every snapshot, which is how the Bridge decides that this feed
        // came from a process an administrator enrolled.
        char agent[96];

        // %LOCALAPPDATA%\n1ssan\configs - the switch file's directory.
        char configDirectory[MAX_PATH];

        // The DLL's status directory, so radar-<pid>.status sits beside
        // cs2-<pid>.status without ever being read as it.
        char statusDirectory[MAX_PATH];
    };

    enum StartResult : uint32_t
    {
        Started = 0,          // observation loop is running
        AlreadyRunning = 1,   // idempotent re-activation
        RefusedNoProcess = 2, // the pid we were handed is not this process
        RefusedBadSchema = 3, // client.dll or the entity list did not resolve
        RefusedNoDirectory = 4,
    };

    using InitializeFn = uint32_t(__cdecl*)(const Request*);
    using ShutdownFn = void(__cdecl*)();

    inline constexpr const char kInitializeExport[] = "RadaInitialize";
    inline constexpr const char kShutdownExport[] = "RadaShutdown";
}
