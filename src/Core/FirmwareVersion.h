#pragma once

namespace NightMare
{
    /// The version this firmware was built as: the git stamp when the project uses
    /// tools/nm-ota/platformio/nm_version_stamp.py, else NM_FIRMWARE_VERSION.
    const char *firmwareVersion();
    /// NM_SOFTWARE_ID, or "" when the project declares none.
    const char *softwareId();
    /// NM_SOFTWARE_NAME, or "".
    const char *softwareName();
}
