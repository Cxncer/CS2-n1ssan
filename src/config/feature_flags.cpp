// n1ssan-dll / src/config/feature_flags.cpp
//
// One small JSON reader, because the question is small: six booleans and a safe
// mode. A key that is not there is left at its default (on), and a malformed
// value is reported and ignored rather than guessed at.

#include "config/feature_flags.h"

#include "diagnostics/log.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
    constexpr int MODULE_COUNT = 6;

    const char* const kNames[MODULE_COUNT] = {
        "inventory", "online", "gloves", "agents", "skins", "spray"
    };

    bool g_enabled[MODULE_COUNT] = { true, true, true, true, true, true };
    bool g_safeMode = false;
    char g_summary[128] = "not loaded";
    char g_disabled[128] = "none";

    // `"key": true` anywhere in the file. False when the key or a boolean is
    // not there, which leaves the caller's default in place.
    bool ReadBool(const std::string& text, const char* key, bool& out)
    {
        const std::string quoted = std::string("\"") + key + "\"";

        size_t at = text.find(quoted);
        if (at == std::string::npos)
            return false;

        at = text.find(':', at + quoted.size());
        if (at == std::string::npos)
            return false;

        ++at;

        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])))
            ++at;

        if (text.compare(at, 4, "true") == 0)
        {
            out = true;
            return true;
        }

        if (text.compare(at, 5, "false") == 0)
        {
            out = false;
            return true;
        }

        return false;
    }

    void Publish()
    {
        std::string summary;
        std::string disabled;

        for (int i = 0; i < MODULE_COUNT; ++i)
        {
            if (!summary.empty())
                summary += ',';

            summary += kNames[i];
            summary += g_enabled[i] ? "=on" : "=off";

            if (g_enabled[i])
                continue;

            if (!disabled.empty())
                disabled += ',';

            disabled += kNames[i];
        }

        std::snprintf(g_summary, sizeof(g_summary), "%s", summary.c_str());
        std::snprintf(g_disabled, sizeof(g_disabled), "%s",
            disabled.empty() ? "none" : disabled.c_str());
    }
}

namespace FeatureFlags
{
    const char* ModuleName(Module module)
    {
        const int index = static_cast<int>(module);

        if (index < 0 || index >= MODULE_COUNT)
            return "unknown";

        return kNames[index];
    }

    void Load(const std::string& configDirectory)
    {
        for (int i = 0; i < MODULE_COUNT; ++i)
            g_enabled[i] = true;

        g_safeMode = false;

        std::string text;

        if (!configDirectory.empty())
        {
            const std::string path = configDirectory + "n1ssan-modules.json";
            std::ifstream file(path, std::ios::binary);

            if (file)
                text.assign(std::istreambuf_iterator<char>(file),
                    std::istreambuf_iterator<char>());

            if (text.empty())
                Log("[modules] %s is not there yet - every subsystem starts on", path.c_str());
        }

        for (int i = 0; i < MODULE_COUNT; ++i)
        {
            bool value = true;

            if (ReadBool(text, kNames[i], value))
                g_enabled[i] = value;
        }

        // Safe mode: the previous session did not clear its marker, so it
        // crashed or was killed. One bad round must not cost a user their next
        // one; the next start runs with the writing subsystems off unless the
        // user (or the Launcher) said `"safeMode": false`.
        //
        // "Crashed" is not the same as "crashed because of this DLL". A fault
        // inside panorama.dll or client.dll is the game's, and the 2026-11-30
        // session that died in panorama.dll+0xD30D0 lost its inventory, skins,
        // gloves, agents and spray the next start for a fault no part of this
        // mod can be fixed by turning off. The crash trap records the faulting
        // module; the blanket stays only for a fault in n1ssan-dll.dll or one
        // no module owns (a corrupted pointer, which could be ours).
        bool explicitMode = false;
        const bool modeGiven = ReadBool(text, "safeMode", explicitMode);
        const bool crashed = LogPreviousSessionCrashed();
        const bool faultWasOurs = LogPreviousSessionFaultWasOurs();

        g_safeMode = modeGiven ? explicitMode : (crashed && faultWasOurs);

        if (g_safeMode)
        {
            for (int i = 0; i < MODULE_COUNT; ++i)
                g_enabled[i] = false;

            Log("[modules] SAFE MODE: the previous session did not close cleanly - "
                "inventory, online, gloves, agents, skins and spray stay off for this session");
        }
        else if (!modeGiven && crashed)
        {
            if (LogPreviousSessionFaultRecorded())
            {
                Log("[modules] the previous session crashed in %s - a game module, "
                    "not this DLL - so every subsystem stays on",
                    LogPreviousSessionFaultName());
            }
            else
            {
                Log("[modules] the previous session ended without a fault record; "
                    "nothing is attributed to this DLL, so every subsystem stays on");
            }
        }

        Publish();

        Log("[modules] %s", g_summary);

        if (std::strcmp(g_disabled, "none") != 0)
            Log("[modules] turned off: %s", g_disabled);
    }

    bool Enabled(Module module)
    {
        const int index = static_cast<int>(module);
        return index >= 0 && index < MODULE_COUNT ? g_enabled[index] : true;
    }

    bool SafeMode()
    {
        return g_safeMode;
    }

    const char* Summary()
    {
        return g_summary;
    }

    const char* DisabledList()
    {
        return g_disabled;
    }
}
