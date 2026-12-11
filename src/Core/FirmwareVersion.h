#pragma once

#include <string.h>
#include <string>

namespace NightMare
{
    /// The version this firmware was built as: the git stamp when the project uses
    /// tools/nm-ota/platformio/nm_version_stamp.py, else NM_FIRMWARE_VERSION.
    const char *firmwareVersion();
    /// NM_SOFTWARE_ID, or "" when the project declares none.
    const char *softwareId();
    /// NM_SOFTWARE_NAME, or "".
    const char *softwareName();
    /// NM_NODE_TYPES: comma-separated type names, or "".
    const char *nodeTypes();
    /// Calls `add(const std::string &)` once per name in NM_NODE_TYPES.
    template <typename Add>
    void forEachNodeType(Add add)
    {
        for (const char *name = nodeTypes(); *name != '\0';)
        {
            const char *comma = strchr(name, ',');
            const size_t length = comma ? static_cast<size_t>(comma - name) : strlen(name);
            add(std::string(name, length));
            name += length + (comma ? 1 : 0);
        }
    }
}
