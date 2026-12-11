// n1ssan-dll / src/config/feature_flags.cpp
//
// One small JSON reader, because the question is small: six booleans. A key that
// is not there is left at its default (on), and a malformed value is reported
// and forgotten rather than guessed at.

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

        // Nothing switches a subsystem off but this file. There is no safe mode
        // any more: a previous session that died left the next one booting with
        // inventory, skins, gloves, agents and spray on. An unattributed crash
        // used to blanket-disable all of them, and the skin a clean start was
        // supposed to inject never arrived. The crash trap still records who
        // faulted; it no longer decides what runs.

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

    const char* Summary()
    {
        return g_summary;
    }

    const char* DisabledList()
    {
        return g_disabled;
    }
}
