#pragma once

namespace NightMare
{
    /// The version this firmware was built as: the git stamp when the project uses
    /// tools/nm-ota/platformio/nm_version_stamp.py, else NM_FIRMWARE_VERSION.
    const char *firmwareVersion();
}
