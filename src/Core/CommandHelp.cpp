#include <NightMare/Features.h>
#if NM_ENABLE_CONSOLE
#include "CommandHelp.h"
#include <vector>

namespace
{
struct CommandHelp
{
    std::string usage;
    std::string description;
};

// Constructed on first use, so a registration from a global constructor works.
std::vector<CommandHelp> &appCommandHelp()
{
    static std::vector<CommandHelp> lines;
    return lines;
}

}

bool addCommandHelp(const std::string &usage, const std::string &description)
{
    if (usage.empty())
        return false;
    for (const CommandHelp &line : appCommandHelp())
        if (line.usage == usage)
            return false;
    appCommandHelp().push_back({usage, description});
    return true;
}

// What this build takes, one command per line, then the application's own.
std::string commandHelpText()
{
    std::string text = "HELP";
    const auto line = [&text](const char *usage) {
        text += '\n';
        text += usage;
    };
#if NM_CONSOLE_BUILTINS
    line("PING");
    line("STATUS");
    line("REBOOT");
    line("TIME [STATUS]");
    line("TIMEZONE [SET <tz>]");
    line("LABEL [SET <label>|CLEAR]");
    line("NAMESPACE [<id> [<root>]|-|RESET]");
    line("ADOPT <address>");
    line("FS LIST|READ <file>|STATUS|DELETE <file>|FORMAT -p");
    line("TEST \"<text>\"");
#if NM_ENABLE_NETWORK
    line("NETWORK GET");
    line("NETWORK TRANSPORT GET|SET <MQTT|ESP_NOW|TCP|AUTO>");
#endif
#if NM_ENABLE_WIFI
    line("NETWORK WIFI GET|ENABLE|DISABLE|IP|SCAN|CHANGE|TXPOWER");
#endif
#if NM_ENABLE_MQTT
    line("NETWORK MQTT GET|ENABLE [REMOTE|LOCAL]|DISABLE");
#endif
#if NM_NETWORK_ESPNOW
    line("NETWORK ESPNOW GET|ENABLE|DISABLE");
#endif
#if NM_NETWORK_TCP
    line("NETWORK TCP GET|ENABLE|DISABLE");
#endif
#if NM_ENABLE_HTTP
    line("HTTPSERVER PRIORITY <high|normal>|STATUS|RESET|ENABLE <1|0>");
#endif
#if NM_ENABLE_WEBSOCKET
    line("WS LIST");
#endif
#endif // NM_CONSOLE_BUILTINS
    line("CONFIG LIST [JSON]|GET <name>|SET <name> <value>|MANIFEST");
#if NM_ENABLE_RESOURCES
    line(">list | >manifest | >raw <topic> <payload> | >drop <name>");
    line("> <name> [get|set <payload>|invoke [payload]|source|advertise|poll]");
#endif
#if NM_ENABLE_TELEMETRY
    line("INFO [<section>] | INFO PUBLISH [SYSTEM|NETWORK|HEARTBEAT]");
#endif
#if NM_ENABLE_JOBS
    line("JOB LIST|CLEAR|DELETE <label|#id>|AT|AFTER|EVERY");
#endif
#if NM_ENABLE_GATEWAY
    line("GATEWAY GET|ENABLE|DISABLE|CLIENTS");
#endif
#if NM_ENABLE_OTA_STREAM
    line("OTA START|DATA|COMMIT|CANCEL|STATUS|CONFIRM|ROLLBACK");
#endif
    for (const CommandHelp &app : appCommandHelp())
    {
        line(app.usage.c_str());
        if (!app.description.empty())
        {
            text += " - ";
            text += app.description;
        }
    }
    return text;
}
#endif
