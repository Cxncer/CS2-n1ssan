// n1ssan-dll / src/rada/trigger.cpp
//
// Reads the Bridge's Rada switch and loads or unloads the radar module in the
// game process. Same shape as LoadMinHook() further up this file: a sibling
// component is resolved by path, loaded dynamically, entered through one
// exported function, and unloaded on teardown. Nothing about observation is
// compiled into n1ssan-dll.dll itself.
//
// Why the switch governs rather than a feature flag: FeatureFlags' contract is
// "a key that is absent means ON" (see config/feature_flags.h - a missing file
// must never empty someone's inventory). Rada needs the opposite default, so it
// gets its own gate instead of corrupting that file's meaning. The switch is
// written only by an authenticated Bridge session, which is what keeps ordinary
// player sessions from starting it even by accident.

#include "rada/trigger.h"
#include "rada/rada_interface.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "diagnostics/log.h"

namespace
{
    std::mutex g_mutex;
    std::string g_bridgeDirectory;
    std::string g_componentPath;

    // Loaded module, its two entry points, and whether it is running. Kept in
    // one place so a reload can never leave the previous copy's handles behind:
    // the DLL already documents that a second loaded copy duplicates hooks, and
    // Rada installs none, but a stale token would be just as confusing.
    HMODULE g_module = nullptr;
    RadaInterface::InitializeFn g_initialize = nullptr;
    RadaInterface::ShutdownFn g_shutdown = nullptr;

    // The token the loaded module was started with. The Bridge enrols one token
    // per login and accepts only that one, so a re-Enable (or a fresh login) has
    // to restart the module: leaving the old copy loaded would keep publishing a
    // token the Bridge no longer knows.
    std::string g_agent;

    std::atomic<bool> g_watcherRunning{ false };
    std::atomic<bool> g_watcherExited{ true };
    std::atomic<bool> g_reportedMissing{ false };

    // Wakes the watcher out of its interval so Shutdown waits for the thread
    // instead of sleeping hopefully, and the thread itself is joined rather than
    // detached: it must not still be inside RadaInitialize when the module is
    // released.
    std::condition_variable g_wake;
    std::thread g_watcher;

    /**
     * Releases the watcher when this DLL detaches with it still joinable.
     *
     * DllMain only calls Rada::Shutdown on an explicit unload (lpReserved ==
     * nullptr), because during process exit the loader lock is held and a
     * watcher inside LoadLibraryExW could never be joined. The side effect was
     * that the still-joinable std::thread reached its static destructor during
     * DLL_PROCESS_DETACH, which calls std::terminate and aborts the game
     * (0xC0000409 in ucrtbase). Declared after g_watcher so it is destroyed
     * first, and detaching is safe here: the process is ending.
     */
    struct WatcherRelease
    {
        ~WatcherRelease()
        {
            // Detaching a watcher that is mid-LoadLibraryExW or mid-FreeLibrary
            // releases this module's code out from under a thread the loader is
            // still using: the fault lands on the next instruction it executes,
            // and the game dies on the way out. Ask it to stop, give it a
            // bounded moment to leave the loader, then let go.
            g_watcherRunning.store(false);
            g_wake.notify_all();

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!g_watcherExited.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));

            if (g_watcher.joinable())
                g_watcher.detach();
        }
    } g_watcherRelease;

    /** The switch file the Bridge writes: n1ssan-rada.json. */
    std::string SwitchPath()
    {
        return g_bridgeDirectory + "n1ssan-rada.json";
    }

    bool ReadSwitch(bool& enabled, std::string& agent)
    {
        std::ifstream file(SwitchPath(), std::ios::binary);
        if (!file)
            return false;

        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());

        // `"enabled": true` - the same tolerant lookup config/feature_flags.cpp
        // uses, because this file is written by Node and read here without a
        // JSON parser in the native side.
        const std::string enabledKey = "\"enabled\"";
        auto at = text.find(enabledKey);
        if (at == std::string::npos)
            return false;

        at = text.find(':', at + enabledKey.size());
        if (at == std::string::npos)
            return false;

        ++at;
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n'))
            ++at;

        enabled = text.compare(at, 4, "true") == 0;

        const std::string agentKey = "\"agent\"";
        at = text.find(agentKey);
        if (at == std::string::npos)
            return false;

        at = text.find('"', at + agentKey.size());
        if (at == std::string::npos)
            return false;

        const auto start = at + 1;
        const auto end = text.find('"', start);
        if (end == std::string::npos || end == start)
            return false;

        agent = text.substr(start, end - start);
        if (agent.size() >= sizeof(RadaInterface::Request::agent))
            return false;

        return enabled;
    }

    void UnloadLocked()
    {
        if (!g_module)
            return;

        // Shut the component down before releasing it, so its thread and its
        // status line are clean for whoever reads them after this session.
        if (g_shutdown)
            g_shutdown();

        const HMODULE dying = g_module;
        g_module = nullptr;
        g_initialize = nullptr;
        g_shutdown = nullptr;
        g_agent.clear();

        ::FreeLibrary(dying);
    }

    void LoadLocked()
    {
        bool enabled = false;
        std::string agent;

        if (!ReadSwitch(enabled, agent) || !enabled || agent.empty())
            return;

        if (g_module)
        {
            if (agent == g_agent)
                return;

            UnloadLocked();
        }

        // This project compiles with UNICODE defined, so the loader resolves to
        // its wide form; widen the ASCII path rather than fight the macro. Paths
        // here are %LOCALAPPDATA% plus an installed file name, both ASCII.
        std::wstring wide;
        for (const char entry : g_componentPath)
            wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(entry)));

        g_module = LoadLibraryExW(wide.c_str(), nullptr, 0);
        if (!g_module)
        {
            // Once per session: an operator without the component installed should
            // see one line in the log, not a new one every half second.
            if (!g_reportedMissing.exchange(true))
                Log("[rada] %s is not there - Rada stays off", g_componentPath.c_str());

            return;
        }

        g_initialize = reinterpret_cast<RadaInterface::InitializeFn>(
            GetProcAddress(g_module, RadaInterface::kInitializeExport));
        g_shutdown = reinterpret_cast<RadaInterface::ShutdownFn>(
            GetProcAddress(g_module, RadaInterface::kShutdownExport));

        if (!g_initialize || !g_shutdown)
        {
            Log("[rada] %s does not export the Rada contract - unloading", g_componentPath.c_str());
            UnloadLocked();
            return;
        }

        const char* statusDirectory = StatusDirectoryPath();

        RadaInterface::Request request{};
        request.size = static_cast<uint32_t>(sizeof(request));
        // The DLL runs inside cs2.exe, so this process IS the one to observe.
        request.processId = GetCurrentProcessId();
        agent.copy(request.agent, sizeof(request.agent) - 1);
        g_bridgeDirectory.copy(request.configDirectory, MAX_PATH - 1);
        if (statusDirectory && *statusDirectory)
            std::string(statusDirectory).copy(request.statusDirectory, MAX_PATH - 1);

        const uint32_t result = g_initialize(&request);

        if (result != RadaInterface::Started && result != RadaInterface::AlreadyRunning)
        {
            Log("[rada] the component refused to start: code %u", result);
            UnloadLocked();
            return;
        }

        g_agent = agent;
    }

    void Watcher()
    {
        g_watcherExited.store(false);

        std::unique_lock lock(g_mutex);

        while (g_watcherRunning.load())
        {
            bool enabled = false;
            std::string agent;

            // The switch file is read outside the lock so teardown is never held
            // up by disk I/O; every load and unload below happens under it, which
            // is what the *Locked names promise and what keeps Shutdown from
            // releasing the module while this thread is inside RadaInitialize.
            lock.unlock();
            const bool switched = ReadSwitch(enabled, agent);
            lock.lock();

            if (!switched || !enabled)
                UnloadLocked();
            else
                LoadLocked();

            g_wake.wait_for(lock, std::chrono::milliseconds(500),
                [] { return !g_watcherRunning.load(); });
        }

        g_watcherExited.store(true);
    }
}

namespace Rada
{
    bool Initialize(const std::string& bridgeDirectory, const std::string& componentPath)
    {
        if (bridgeDirectory.empty() || componentPath.empty())
        {
            Log("[rada] no Bridge directory or component path - Rada is unavailable this session");
            return false;
        }

        {
            std::lock_guard lock(g_mutex);
            g_bridgeDirectory = bridgeDirectory;
            g_componentPath = componentPath;
        }

        if (g_watcher.joinable())
        {
            // A previous watcher is still running: stop it before replacing it,
            // or assigning to the thread would terminate the process.
            g_watcherRunning = false;
            g_wake.notify_all();
            g_watcher.join();
        }

        {
            std::lock_guard lock(g_mutex);
            g_watcherRunning = true;
            g_watcher = std::thread(Watcher);
        }

        // Deliberately not reported as a subsystem of the skin runtime: Rada is
        // an operator tool, and a failure here leaves Armory exactly as it was.
        Log("[rada] trigger armed (component %s)", componentPath.c_str());
        return true;
    }

    void Shutdown()
    {
        {
            std::lock_guard lock(g_mutex);
            g_watcherRunning = false;
        }
        g_wake.notify_all();

        // Waits for the watcher to leave the loop, rather than assuming 50 ms was
        // enough: it may be mid-load, and unloading underneath it faults.
        if (g_watcher.joinable())
            g_watcher.join();

        std::lock_guard lock(g_mutex);
        UnloadLocked();
    }
}
