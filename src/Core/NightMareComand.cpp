#include <NightMare/Features.h>
#if NM_ENABLE_CONSOLE
#include "NightMareCommand.h"
#include "ConfigManager.h"
#include "DeviceIdentity.h"
#include "FirmwareVersion.h"
#include "Time.h"
#include <esp_system.h>
#include <cmath>
#include <cstring>
#include "CommandHelp.h"
#include <Network/Connectivity.h>
#include <Core/ConsoleOut.h>
#if NM_ENABLE_OTA_STREAM
#include <Ota/OtaService.h>
#include <Ota/OtaCodec.h>
#endif
#if NM_ENABLE_RESOURCES
#include "ResourcesManager.h"
#endif
#if NM_ENABLE_SCHEDULER
#include "Scheduler.h"
#endif
#if NM_ENABLE_TELEMETRY
#include "Telemetry.h"
#endif
#if NM_ENABLE_NETWORK
#include <Network/NmConnectionInternal.h>
#include <Network/GatewayCandidate.h>
#endif
#if NM_ENABLE_WIFI_RADIO
#include <Network/WiFiRadio/NmWifiRadioService.h>
#endif
#if NM_ENABLE_MQTT
#include <Network/MQTT/NmMqttConnection.h>
#endif
#if NM_NETWORK_TCP
#include <Network/Tcp/NmTcpConnection.h>
#endif
#if NM_NETWORK_ESPNOW
#include <Network/EspNow/NmEspNowConnection.h>
#include <Network/EspNow/EspNowClient.h>
#endif
#if NM_ENABLE_GATEWAY
#include <Gateway/GatewayCommands.h>
#endif
#if NM_CONSOLE_BUILTINS
#include "Storage.h"
#endif

#if NM_ENABLE_GATEWAY && NM_ENABLE_WIFI
// True for a "set" that would turn off the Wi-Fi a gateway's uplink runs on.
static bool disablesUplinkWifi(const std::string &configCommand)
{
    std::string words[3];
    size_t position = 0;
    for (std::string &word : words)
    {
        while (position < configCommand.length() && isspace((unsigned char)configCommand[position]))
            ++position;
        while (position < configCommand.length() && !isspace((unsigned char)configCommand[position]))
            word += configCommand[position++];
    }
    return NightMare::Text::equalsIgnoreCase(words[0], "set") &&
           NightMare::Text::equalsIgnoreCase(words[1], "nightmare:connection:wifi_enabled") &&
           !NightMare::Text::equalsIgnoreCase(words[2], "true") && words[2] != "1";
}
#endif

#if NM_ENABLE_WIFI
// "AUTO" or a dBm value such as "8.5" -> the driver's quarter-dBm level. Exact
// only: 9 is rejected rather than rounded to 8.5.
static bool parseTxPowerArg(std::string arg, int &quarterDbm)
{
    NightMare::Text::trim(arg);
    NightMare::Text::toUpper(arg);
    if (arg == "AUTO")
    {
        quarterDbm = NightMare::NM_TX_POWER_AUTO;
        return true;
    }
    if (arg.length() == 0)
        return false;
    const float dbm = NightMare::Text::toFloat(arg);
    const int quarter = static_cast<int>(dbm * 4.0f + (dbm < 0 ? -0.5f : 0.5f));
    if (quarter == NightMare::NM_TX_POWER_AUTO || std::fabs(dbm * 4.0f - quarter) > 0.01f ||
        !WiFi_isValidTxPower(quarter))
        return false;
    quarterDbm = quarter;
    return true;
}
#endif

/// @brief  Global function pointer to the command resolver function. This function should be set by the user of the library to handle incoming commands.
NightMareResults (*resolveCommand)(const NightMareMessage &message) = nullptr;

void setCommandResolver(NightMareResults (*resolver)(const NightMareMessage &message))
{
    resolveCommand = resolver;
}

/// @brief Parses a command string into a NightMareMessage struct.
/// @param message The command string to parse.
/// @return A NightMareMessage struct containing the parsed command and its arguments.
NightMareMessage parseNightMareMessage(const std::string &message)
{
    /* NightMare Message Parser:

    input: "COMMAND SUBCOMMAND ARG0 ARG1 ARG2 ARG3 ARG4"
    output: NightMareMessage {
        command: "COMMAND",
        subcommand: "SUBCOMMAND", //Equals to args[0]
        args: ["ARG0", "ARG1", "ARG2", "ARG3", "ARG4"]
    }
        notes:
        1- command and subcommand are converted to uppercase, args are kept as is.
        2- when we meet a " in the beginning of a word, we will consider everything until the next " as a single argument, and we will remove the " from the argument.
        3- if we meet a " in the middle of a word, it is considered as part of the argument, and we will not remove it.

    */
    NightMareMessage parsedMsg;
    std::string current_string = "";
    int index = 0;
    bool in_quotes = false;
    std::string quote = "";
    for (size_t i = 0; i < message.length(); i++)
    {
        char c = message[i];
        if (c == ' ' && !in_quotes)
        {
            index++;
            continue;
        }
        if (c == '\"')
        {
            in_quotes = !in_quotes;
            if (in_quotes)
                quote = "";
            else
            {
                if (quote.length() == 0)
                    quote = "\"";
                if (index == 0)
                    parsedMsg.command += quote;
                else if (index < 5)
                    parsedMsg.args[index - 1] += quote;
                quote = "";
            }
            continue;
        }
        if (in_quotes)
        {
            quote += c;
        }
        else
        {
            if (index == 0)
                parsedMsg.command += c;
            else if (index < 6)
                parsedMsg.args[index - 1] += c;
        }
    }
    NightMare::Text::toUpper(parsedMsg.command);
    parsedMsg.subcommand = parsedMsg.args[0];
    NightMare::Text::toUpper(parsedMsg.subcommand);
    return parsedMsg;
}

/// @brief Checks a string against a length limit, saying by how much it overran.
/// Takes a const reference so it can be pointed at an incoming payload directly, which is the
/// point: MQTT, HTTP, WS and TCP hand the parser an unbounded buffer they never sized themselves.
/// @param str The string to check.
/// @param maxLength The limit to enforce.
/// @param error Set to the reason when this returns false; left alone on success.
/// @return True when `str` is within the limit, false when it overran.
bool ensureSize(const std::string &str, size_t maxLength, std::string &error)
{
    if (str.length() <= maxLength)
        return true;
    error = "input too long: " + std::to_string((uint32_t)str.length()) + " chars, limit is " + std::to_string((uint32_t)maxLength);
    return false;
}

/// @brief Every ASCII blank separates tokens, not just ' '. MQTT, HTTP, WS and TCP pass their
/// payload straight through untrimmed, so a trailing \r or \n is routine on those sources.
static inline bool isTokenSeparator(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

/// @brief Files one finished token into the message. Slot 0 is the command, the rest are args.
/// @return False when there are more tokens than slots, having marked `msg` invalid.
static bool storeToken(NightMareMessage &msg, uint8_t slot, const std::string &token)
{
    if (slot == 0)
    {
        msg.command = token;
        return true;
    }
    if (slot > NM_MAX_ARGS)
    {
        msg.valid = false;
        msg.error = "too many arguments, limit is " + std::to_string(NM_MAX_ARGS);
        return false;
    }
    msg.args[slot - 1] = token;
    return true;
}

/// Where the scan currently is. Keeping this explicit is what lets the quoted and unquoted paths
/// share a single flush point, so they cannot drift apart the way the original parser's two
/// bounds checks did.
enum NightMareParseState
{
    NM_PARSE_SEP,   // between tokens
    NM_PARSE_WORD,  // inside an unquoted token
    NM_PARSE_QUOTED // inside a "..." section
};

/// @brief Parses a raw command line into command / subcommand / args.
///
/// Grammar: `COMMAND ARG0 ARG1 ...`, where ARG0 doubles as the subcommand. Command and subcommand
/// are uppercased; args keep their case.
///   - Any run of whitespace separates tokens, so extra spaces never shift an argument's position.
///   - A `"` toggles quoting and is removed. Adjacent sections join, so `a"b c"d` is one token
///     `ab cd`, and `""` is an argument that is present but empty.
///   - A `\` escapes only the two delimiters: \" is a literal " and \` a literal `. Before anything
///     else the backslash is kept exactly as typed, so \b stays \b and paths survive a round trip.
///     A backslash is therefore never doubled, and never removable either -- for content that must
///     contain a literal \" use a fence, where nothing is interpreted at all.
///   - A backtick fence takes everything up to its closing fence verbatim -- no escapes, no quote
///     handling. An opening run of N backticks closes on a run of exactly N, so content containing
///     a backtick just opens wider. This is what makes a nested command readable:
///       JOB AFTER t 20 `WS "hi"`        instead of        JOB AFTER t 20 "WS \"hi\""
///     An empty literal is not expressible; use "" for that.
///
/// Malformed input is reported rather than guessed at: check `valid` before using the result.
/// @param message The command string to parse.
/// @return The parsed message, or one with `valid` false and `error` set.
NightMareMessage parseNightMareMessage2(const std::string &message)
{
    NightMareMessage msg;

    if (!ensureSize(message, NM_MAX_MESSAGE_LEN, msg.error))
    {
        msg.valid = false;
        return msg;
    }

    // One allocation, reused for every token, so the scan itself never reallocates. Checked because
    // token += c discards its own failure: on a dead heap it would truncate silently and hand back
    // a confidently wrong parse, which is the one thing this parser exists to prevent.
    std::string token;
    if (!NightMare::Text::tryReserve(token, message.length()))
    {
        msg.valid = false;
        msg.error = "out of memory reserving " + std::to_string((uint32_t)message.length()) + " chars";
        return msg;
    }

    NightMareParseState state = NM_PARSE_SEP;
    uint8_t slot = 0; // 0 is the command word; slot N lands in args[N - 1]

    for (size_t i = 0; i < message.length(); i++)
    {
        char c = message[i];

        // A backslash escapes only the two delimiters. Before anything else it is kept as typed and
        // the next character is left to the normal rules, so /a\b.json and C:\tmp round-trip
        // unchanged and a backslash never has to be doubled.
        if (c == '\\')
        {
            char next = (i + 1 < message.length()) ? message[i + 1] : '\0';
            if (next == '"' || next == '`')
                token += message[++i];
            else
                token += '\\';
            if (state == NM_PARSE_SEP)
                state = NM_PARSE_WORD; // a token that opens with a backslash has still started
            continue;
        }
        // A backtick fence takes its contents verbatim: no escapes, no quote handling, whitespace
        // exactly as typed. An opening run of N backticks is closed by a run of exactly N, so a
        // literal that must itself contain a backtick just opens with more of them -- the common
        // case still costs one byte a side. Inside "..." a backtick is only a character.
        if (c == '`' && state != NM_PARSE_QUOTED)
        {
            size_t fence = 1;
            while (i + fence < message.length() && message[i + fence] == '`')
                fence++;
            size_t j = i + fence; // first content character
            bool closed = false;
            while (j < message.length())
            {
                if (message[j] != '`')
                {
                    token += message[j++];
                    continue;
                }
                size_t run = 1;
                while (j + run < message.length() && message[j + run] == '`')
                    run++;
                if (run == fence)
                {
                    i = j + fence - 1; // the outer i++ lands just past the closing fence
                    closed = true;
                    break;
                }
                for (size_t k = 0; k < run; k++) // a run of the wrong length is content
                    token += '`';
                j += run;
            }
            if (!closed)
            {
                msg.valid = false;
                msg.error = "unterminated ` literal";
                return msg;
            }
            if (state == NM_PARSE_SEP)
                state = NM_PARSE_WORD;
            continue;
        }
        if (c == '"')
        {
            // Entering a quote from SEP starts the token, which is what makes "" come back as an
            // empty argument rather than being lost or turning into a literal quote.
            state = (state == NM_PARSE_QUOTED) ? NM_PARSE_WORD : NM_PARSE_QUOTED;
            continue;
        }
        if (state != NM_PARSE_QUOTED && isTokenSeparator(c))
        {
            // Only a WORD -> SEP transition advances the slot, so a run of blanks counts once.
            if (state == NM_PARSE_WORD)
            {
                if (!storeToken(msg, slot++, token))
                    return msg;
                token = ""; // keeps the reserved buffer, so this costs no allocation
                state = NM_PARSE_SEP;
            }
            continue;
        }
        token += c;
        if (state == NM_PARSE_SEP)
            state = NM_PARSE_WORD;
    }

    if (state == NM_PARSE_QUOTED)
    {
        msg.valid = false;
        msg.error = "unterminated quote";
        return msg;
    }
    if (state == NM_PARSE_WORD && !storeToken(msg, slot++, token))
        return msg;
    if (slot == 0)
    {
        // Nothing but separators. Reachable from any connection that does not trim its payload,
        // where a bare "\r\n" would otherwise parse "successfully" into an empty command.
        msg.valid = false;
        msg.error = "empty command";
        return msg;
    }

    msg.argc = slot - 1; // slot counts the command word, argc does not
    NightMare::Text::toUpper(msg.command);
    msg.subcommand = msg.args[0];
    NightMare::Text::toUpper(msg.subcommand);
    return msg;
}

#if NM_CONSOLE_BUILTINS
/// Maximum directory depth walked by FS LIST; bounds the recursion on a fixed-size stack.
#define FS_LIST_MAX_DEPTH 4
/// JSON capacity for the FS LIST response. Overflow is reported instead of silently truncated.
#define FS_LIST_JSON_CAPACITY 4096

/// @brief Recursively appends every entry under a directory to `files` as {name, size} objects.
/// Names are full paths from the FS root, so the flat array still describes the whole tree;
/// directories are listed with a trailing slash and a size of 0.
/// @param files The array to append the entries to.
/// @param path Directory to walk, with a leading slash and no trailing slash ("" for the root).
/// @param depth Remaining levels to descend; recursion stops at 0.
static void listFileTree(JsonArray &files, const std::string &path, uint8_t depth)
{
    std::vector<NightMare::Storage::Entry> entries;
    if (!NightMare::Storage::list(entries))
        return;
    for (const auto &entry : entries)
    {
        JsonObject entryObj = files.add<JsonObject>();
        entryObj["name"] = entry.name;
        entryObj["size"] = entry.size;
    }
    (void)path;
    (void)depth;
}

static NightMareResults executeAdoptCommand(const std::string &newName, NightmareContext context)
{
    NightMareResults result;
    result.result = false;
    result.context = context;
    if (!DeviceIdentity::validDeviceName(newName))
    {
        result.response = "Invalid device name.";
        return result;
    }
    if (!gDeviceIdentity.beginAdoption(newName))
    {
        result.response = gDeviceIdentity.hasPendingIdentityCleanup()
                              ? "Cannot adopt while identity cleanup is pending."
                              : "Could not persist the new device name.";
        return result;
    }

    JsonDocument doc;
    doc["address"] = newName;
    const bool rebootRequired = gDeviceIdentity.getDeviceName() != newName;
    doc["active_address"] = gDeviceIdentity.getDeviceName();
    doc["reboot_required"] = rebootRequired;
    serializeJson(doc, result.response);
    result.result = true;
    return result;
}

static void refreshIdentityDocuments();

// The label is display only: it changes at once, no reboot, no topic moves.
static NightMareResults executeLabelCommand(const std::string &label, NightmareContext context)
{
    NightMareResults result;
    result.result = false;
    result.context = context;
    if (!DeviceIdentity::validLabel(label))
    {
        result.response = "Invalid label: at most 64 characters, no control characters.";
        return result;
    }
    if (!gDeviceIdentity.setLabel(label))
    {
        result.response = "Could not persist the label.";
        return result;
    }
    refreshIdentityDocuments();
    JsonDocument doc;
    doc["label"] = gDeviceIdentity.getLabel();
    doc["address"] = gDeviceIdentity.getDeviceName();
    serializeJson(doc, result.response);
    result.result = true;
    return result;
}

static std::string joinArgs(const NightMareMessage &message, int first)
{
    std::string text;
    for (int i = first; i < message.argc; ++i)
    {
        if (!text.empty())
            text += ' ';
        text += message.args[i];
    }
    return text;
}

static void refreshIdentityDocuments()
{
#if NM_ENABLE_NETWORK
    if (NightMare::GetConnectionState() == NightMare::ConnectionState::CONNECTED)
    {
        NightMare::PublishText(gDeviceIdentity.topic("status"), NightMare::ConnectionDeviceStatusJson(true), true);
#if NM_ENABLE_TELEMETRY
        Telemetry.publishInfo(InfoType::INFO);
#endif
    }
#endif
}


// The namespace is persisted and applies after reboot (like an adopted address). Nothing
// reads it yet (NS-L1), so a change has no effect on topics today.
static std::string namespaceStateJson(bool changed)
{
    JsonDocument doc;
    doc["namespace"] = gDeviceIdentity.getNamespace();
    doc["topic_root"] = gDeviceIdentity.getTopicRoot();
    const std::string storedNamespace = gDeviceIdentity.storedNamespace();
    const std::string storedRoot = gDeviceIdentity.storedTopicRoot();
    doc["stored_namespace"] = storedNamespace;
    doc["stored_topic_root"] = storedRoot;
    doc["reboot_required"] = changed && (storedNamespace != gDeviceIdentity.getNamespace() ||
                                         storedRoot != gDeviceIdentity.getTopicRoot());
    std::string json;
    serializeJson(doc, json);
    return json;
}

static NightMareResults executeNamespaceCommand(const NightMareMessage &message, NightmareContext context)
{
    NightMareResults result;
    result.result = false;
    result.context = context;
    result.response = "Usage: NAMESPACE | NAMESPACE <id> [<root>] | NAMESPACE - | NAMESPACE RESET";
    if (message.argc == 0)
    {
        result.response = namespaceStateJson(false);
        result.result = true;
        return result;
    }
    if (message.argc > 2)
        return result;
    const std::string &id = message.args[0];
    if (message.argc == 1 && message.subcommand == "RESET")
    {
        if (!gDeviceIdentity.resetNamespace())
        {
            result.response = "Could not persist the namespace.";
            return result;
        }
    }
    else if (message.argc == 1 && id == "-")
    {
        if (!gDeviceIdentity.setNamespace(std::string()))
        {
            result.response = "Could not persist the namespace.";
            return result;
        }
    }
    else
    {
        if (!DeviceIdentity::validNamespace(id))
        {
            result.response = "Invalid namespace: 1-16 characters of a-z, 0-9 and '-', starting with a letter.";
            return result;
        }
        if (message.argc == 2 && !DeviceIdentity::validTopicRoot(message.args[1]))
        {
            result.response = "Invalid topic root: one topic segment of 1-16 characters, no '/', '+', '#' or control characters.";
            return result;
        }
        if (!gDeviceIdentity.setNamespace(id, message.argc == 2 ? message.args[1] : std::string()))
        {
            result.response = "Could not persist the namespace.";
            return result;
        }
    }
    result.response = namespaceStateJson(true);
    result.result = true;
    return result;
}
static NightMareResults executeTimezoneCommand(const std::string &timezone,
                                               NightmareContext context)
{
    NightMareResults result;
    result.result = false;
    result.context = context;
    if (!DeviceIdentity::validTimezone(timezone))
    {
        result.response = "Invalid timezone: use a non-empty POSIX TZ string up to 128 characters.";
        return result;
    }
    if (!gDeviceIdentity.setTimezone(timezone))
    {
        result.response = "Could not persist or apply timezone.";
        return result;
    }
    refreshIdentityDocuments();
    JsonDocument doc;
    doc["timezone"] = gDeviceIdentity.getTimezone();
    serializeJson(doc, result.response);
    result.result = true;
    return result;
}
#endif

#if NM_ENABLE_JOBS
/// Parse a decimal job time or ID without accepting signs or trailing text.
static bool parseJobNumber(const std::string &text, uint32_t &value)
{
    if (text.length() == 0)
        return false;
    uint64_t parsed = 0;
    for (size_t i = 0; i < text.length(); ++i)
    {
        char digit = text[i];
        if (digit < '0' || digit > '9')
            return false;
        parsed = parsed * 10 + static_cast<uint8_t>(digit - '0');
        if (parsed > UINT32_MAX)
            return false;
    }
    value = static_cast<uint32_t>(parsed);
    return true;
}

// Every JOB command works on USER jobs only: what arrives as text can neither
// see nor remove the jobs the framework and application schedule in C++.
static NightMareResults executeJobCommand(const NightMareMessage &message, NightmareContext context)
{
    constexpr SchedulerJobScope Scope = SchedulerJobScope::USER;
    NightMareResults result;
    result.result = false;
    result.context = context;

    if (message.subcommand == "LIST")
    {
        result.response = gScheduler.list(Scope);
        result.result = result.response.length() != 0;
        if (!result.result)
            result.response = "Could not list jobs.";
    }
    else if (message.subcommand == "CLEAR")
    {
        result.result = gScheduler.clear(Scope);
        result.response = result.result ? "All user jobs cleared." : "Could not clear persisted jobs.";
    }
    else if (message.subcommand == "DELETE")
    {
        const std::string &target = message.args[1];
        if (target.length() == 0)
            result.response = "Usage: JOB DELETE <label|#id>";
        else if (target[0] == '#')
        {
            uint32_t id = 0;
            if (!parseJobNumber(NightMare::Text::slice(target, 1), id))
                result.response = "Invalid job ID.";
            else
            {
                result.result = gScheduler.remove(id, Scope);
                result.response = result.result ? "Job deleted." : "Job not found.";
            }
        }
        else
        {
            result.result = gScheduler.remove(target, Scope);
            result.response = result.result ? "Job deleted." : "Job not found.";
        }
    }
    else if (message.subcommand == "AT" || message.subcommand == "AFTER" ||
             message.subcommand == "EVERY")
    {
        const std::string &label = message.args[1];
        uint32_t when = 0;
        std::string command;
        std::string clock;
        if (message.subcommand == "EVERY")
        {
            clock = message.args[2];
            NightMare::Text::toUpper(clock);
            command = message.args[4];
            if (clock != "WALL" && clock != "MONO")
            {
                result.response = "Clock must be WALL or MONO.";
                return result;
            }
            if (!parseJobNumber(message.args[3], when) || when == 0)
            {
                result.response = "Invalid job interval.";
                return result;
            }
        }
        else
        {
            command = message.args[3];
            if (!parseJobNumber(message.args[2], when))
            {
                result.response = "Invalid job time or delay.";
                return result;
            }
        }
        if (label.length() == 0 || command.length() == 0)
        {
            result.response = "A job needs a label and a command.";
            return result;
        }

        int32_t id = -1;
        if (message.subcommand == "AT")
            id = gScheduler.atWall(label, command, when, Scope);
        else if (message.subcommand == "AFTER")
            id = gScheduler.after(label, command, when, Scope);
        else if (clock == "WALL")
            id = gScheduler.everyWall(label, command, when, Scope);
        else
            id = gScheduler.everyMonotonic(label, command, when, Scope);
        result.result = id >= 0;
        if (result.result)
            result.response = std::string("Job created with ID ") + std::to_string(id);
        else
            result.response = "Could not create job (invalid time, duplicate label, full list, or storage unavailable).";
    }
    else
    {
        result.response = "Usage: JOB LIST | CLEAR | DELETE <label|#id> | AT <label> <epoch_s> \"<command>\" | AFTER <label> <delay_ms> \"<command>\" | EVERY <label> <WALL|MONO> <interval> \"<command>\"";
    }
    return result;
}
#endif // NM_ENABLE_JOBS

/// Parse and run one command through the built-in handler or registered resolver.
NightMareResults handleNightMareCommand(const std::string &message, NightmareContext context)
{
    NightMareResults result;
    result.response = "No command resolved";
    result.result = true;
    result.context = context;
    if (message.length() == 0)
    {
        result.result = false;
        result.response = "Empty command";
        return result;
    }

#if NM_ENABLE_RESOURCES
    // Resource commands deliberately bypass the generic command parser: the
    // text after the routing separator is an opaque MQTT-compatible payload,
    // not a list of console arguments, and may use the resource payload limit.
    size_t commandStart = 0;
    while (commandStart < message.length() && isTokenSeparator(message[commandStart]))
        ++commandStart;
    if (commandStart < message.length() && message[commandStart] == '>')
    {
        const std::string expression = NightMare::Text::slice(message, commandStart + 1);
        if (!ensureSize(expression, NetResourceMaxCommandLength, result.response))
        {
            result.result = false;
            result.response = "ERROR: " + result.response;
            return result;
        }
        const ActionResult resourceResult = gResourcesManager.executeCommand(expression);
        result.result = resourceResult.success;
        result.response = resourceResult.result;
        if (!result.result && !NightMare::Text::startsWith(result.response, "ERROR:"))
            result.response = "ERROR: " + result.response;
        return result;
    }
#endif

#if NM_ENABLE_OTA_STREAM
    // `OTA DATA` carries a whole chunk as base64 (724 characters for 512 bytes), more than
    // NM_MAX_MESSAGE_LEN, and has no use for the tokenizer: it is checked against its own
    // limit and decoded in place. Every other OTA command takes the normal path.
    if (NightMare::Ota::isDataLine(message))
        return NightMare::Ota::executeData(message, context);
#endif

    // ensureSize returns true when the message fits, so the rejection is the negated case.
    if (!ensureSize(message, NM_MAX_MESSAGE_LEN, result.response))
    {
        result.result = false;
        return result;
    }

    // CONFIG is a raw namespace adapter into ConfigManager. It bypasses the
    // generic tokenizer so everything after `set <name>` reaches NetCodec and
    // the change handler as one unchanged payload.
    size_t configCommandStart = 0;
    while (configCommandStart < message.length() &&
           isTokenSeparator(message[configCommandStart]))
        ++configCommandStart;
    size_t configCommandEnd = configCommandStart;
    while (configCommandEnd < message.length() &&
           !isTokenSeparator(message[configCommandEnd]))
        ++configCommandEnd;
    std::string commandName = NightMare::Text::slice(message, configCommandStart, configCommandEnd);
    if (NightMare::Text::equalsIgnoreCase(commandName, "CONFIG"))
    {
        size_t configStart = configCommandEnd;
        while (configStart < message.length() && isTokenSeparator(message[configStart]))
            ++configStart;
        const std::string configCommand = NightMare::Text::slice(message, configStart);
#if NM_ENABLE_GATEWAY && NM_ENABLE_WIFI
        // Remotely, that would be the last command the gateway ever received.
        if (context.msgSource != NM_CMD_SRC_SERIAL && disablesUplinkWifi(configCommand))
        {
            result.result = false;
            result.response = "ERROR: serial only: this would cut the gateway's uplink";
            return result;
        }
#endif
        result.response = configManager().handle(configCommand);
        result.result = !NightMare::Text::startsWith(result.response, "ERROR:");
        return result;
    }

    NightMareMessage parsedMsg = parseNightMareMessage2(message);
    if (!parsedMsg.valid)
    {
        // Without this the whole point of the new parser is lost: a malformed line would fall
        // through every branch and come back as "unrecognized" instead of saying what was wrong.
        result.result = false;
        result.response = "Parse error: " + parsedMsg.error;
        return result;
    }
    if (parsedMsg.command == "HELP")
    {
        result.result = true;
        result.response = commandHelpText();
        return result;
    }
#if NM_ENABLE_JOBS
    if (parsedMsg.command == "JOB")
        return executeJobCommand(parsedMsg, context);
#endif
#if NM_ENABLE_GATEWAY
    if (parsedMsg.command == "GATEWAY")
        return executeGatewayCommand(parsedMsg, context);
#endif
#if NM_ENABLE_OTA_STREAM
    if (parsedMsg.command == "OTA")
        return NightMare::Ota::executeCommand(parsedMsg, context);
#endif
#if NM_ENABLE_TELEMETRY
    // INFO [section]            query: the aggregate, or one section of it
    // INFO PUBLISH [document]   publish INFO (default), SYSTEM, NETWORK or HEARTBEAT
    if (parsedMsg.command == "INFO")
    {
        if (parsedMsg.subcommand == "PUBLISH")
        {
            const InfoType type = getInfoType(parsedMsg.args[1]);
            if (type != InfoType::INFO && type != InfoType::SYSTEM &&
                type != InfoType::NETWORK && type != InfoType::HEARTBEAT)
            {
                result.result = false;
                result.response = type == InfoType::INVALID
                                      ? "Unknown INFO section."
                                      : "Only INFO, SYSTEM, NETWORK and HEARTBEAT are published documents.";
            }
            else
            {
                result.result = Telemetry.publishInfo(type);
                result.response = result.result ? "OK" : "INFO publish failed.";
            }
        }
        else
        {
            const TelemetryResult info = Telemetry.getInfo(parsedMsg.subcommand);
            result.result = info.valid;
            result.response = info.valid
                                  ? info.data
                                  : "Usage: INFO [IDENTITY|HARDWARE|BUILD|BOOT|SYSTEM|NETWORK|HEARTBEAT]"
                                    " | INFO PUBLISH [SYSTEM|NETWORK|HEARTBEAT]";
        }
        return result;
    }
#endif
#if NM_CONSOLE_BUILTINS
    bool prehandled = true;
    // Basic commands that can be handled without a resolver
    // ADOPT moves the address (the topic root): a board replacing another
    // takes over its address. Reboot, then the old root is cleaned up.
    if (parsedMsg.command == "ADOPT")
    {
        if (parsedMsg.argc != 1)
        {
            result.result = false;
            result.response = "Usage: ADOPT <address>   (to rename, use LABEL SET <label>)";
        }
        else
            return executeAdoptCommand(parsedMsg.args[0], context);
    }
    // The name people read. Quote a label with spaces, or give several words.
    else if ((parsedMsg.command == "CHANGE" && parsedMsg.subcommand == "NAME") ||
             (parsedMsg.command == "LABEL" && parsedMsg.subcommand == "SET"))
    {
        if (parsedMsg.argc < 2)
        {
            result.result = false;
            result.response = "Usage: LABEL SET <label> | CHANGE NAME <label>";
        }
        else
            return executeLabelCommand(joinArgs(parsedMsg, 1), context);
    }
    else if (parsedMsg.command == "LABEL" && (parsedMsg.subcommand == "CLEAR" || parsedMsg.argc == 0))
    {
        if (parsedMsg.subcommand == "CLEAR")
            return executeLabelCommand(std::string(), context);
        JsonDocument doc;
        doc["label"] = gDeviceIdentity.getLabel();
        doc["address"] = gDeviceIdentity.getDeviceName();
        serializeJson(doc, result.response);
        result.result = true;
    }
    else if (parsedMsg.command == "TIMEZONE")
    {
        if (parsedMsg.argc == 0)
        {
            JsonDocument doc;
            doc["timezone"] = gDeviceIdentity.getTimezone();
            serializeJson(doc, result.response);
            result.result = true;
        }
        else if (parsedMsg.argc == 2 && parsedMsg.subcommand == "SET")
            return executeTimezoneCommand(parsedMsg.args[1], context);
        else
        {
            result.result = false;
            result.response = "Usage: TIMEZONE [SET <posix-tz>]";
        }
    }
    else if (parsedMsg.command == "CHANGE" && parsedMsg.subcommand == "TIMEZONE")
    {
        if (parsedMsg.argc != 2)
        {
            result.result = false;
            result.response = "Usage: CHANGE TIMEZONE <posix-tz>";
        }
        else
            return executeTimezoneCommand(parsedMsg.args[1], context);
    }
    else if (parsedMsg.command == "NAMESPACE")
    {
        return executeNamespaceCommand(parsedMsg, context);
    }
    else if (parsedMsg.command == "PING")
    {
        result.response = "PONG";
    }
    else if (parsedMsg.command == "STATUS")
    {
        // A list a person reads on a console or over any text channel: one fact per
        // row, as the response of a single command.
        std::string text;
        auto row = [&text](const char *label, const std::string &value)
        {
            if (!text.empty())
                text += '\n';
            text += label;
            for (size_t i = std::strlen(label); i < 12; ++i)
                text += ' ';
            text += value;
        };
        text = "STATUS";
        text.append(6, ' ');
        text += "VALUE";

        const uint32_t uptimeS = NightMare::Platform::monotonicMillis() / 1000;
        char uptime[24];
        std::snprintf(uptime, sizeof(uptime), "%luh%02lum%02lus",
                      static_cast<unsigned long>(uptimeS / 3600),
                      static_cast<unsigned long>(uptimeS / 60 % 60),
                      static_cast<unsigned long>(uptimeS % 60));
        row("name", gDeviceIdentity.getDisplayName());
        row("address", gDeviceIdentity.getDeviceName());
        row("firmware", NightMare::firmwareVersion());
        row("uptime", uptime);
        row("free heap", std::to_string(esp_get_free_heap_size()) + " bytes");
#if NM_ENABLE_WIFI_RADIO
        row("wifi radio", NightMare::ConnectivityStateName(NightMare::WiFiRadio_state()));
#endif
#if NM_ENABLE_WIFI
        {
            const NightMare::WiFiInfo wifi = WiFi_info();
            std::string value = NightMare::ConnectivityStateName(NightMare::WiFiIP_state());
            if (wifi.state == NightMare::WiFiState::CONNECTED)
                value += " " + wifi.ip + " (" + wifi.ssid + ", " + std::to_string(wifi.rssi) + " dBm)";
            row("wifi ip", value);
        }
#endif
#if NM_ENABLE_MQTT
        row("mqtt", std::string(NightMare::ConnectivityStateName(NightMare::Mqtt_state())) + " (" +
                        NightMare::MqttProfileName(NightMare::Mqtt_profile()) + ")");
#endif
#if NM_NETWORK_ESPNOW
        row("esp-now", NightMare::ConnectivityStateName(NightMare::EspNow_state()));
#endif
#if NM_ENABLE_NETWORK
        row("active", std::string(NightMare::ConnectionTypeName(NightMare::GetActiveConnection())) + " (" +
                          NightMare::ConnectionStateName(NightMare::GetConnectionState()) + ")");
        row("preferred", NightMare::ConnectionTypeName(NightMare::GetPreferredConnection()));
#endif
        result.response = text;
        result.result = true;
    }
    else if (parsedMsg.command == "REBOOT")
    {
        esp_restart();
        result.response = "Rebooting...";
    }
    else if (parsedMsg.command == "TEST")
    {
        NightMareMessage testMsg = parseNightMareMessage(parsedMsg.args[0]);
        std::string res = "Parsed Test Message: \n";
        res += "Command: " + testMsg.command + "\n";
        res += "Subcommand: " + testMsg.subcommand + "\n";
        res += "Args: [";
        for (int i = 0; i < 5; i++)
        {
            res += testMsg.args[i];
            if (i < 4)
                res += ", ";
        }
        res += "]";
        result.response = res;
        result.result = true;
    }
    else if (parsedMsg.command == "TIME")
    {
        if (parsedMsg.argc > 1 || (parsedMsg.argc == 1 && parsedMsg.subcommand != "STATUS"))
        {
            result.result = false;
            result.response = "Usage: TIME [STATUS]";
        }
        else
        {
            const time_t epoch = NightMare::Time::now();
            const bool clockValid = NightMare::Time::valid();
            JsonDocument doc;
            doc["synced"] = clockValid && SystemState.get(SystemFlag::TimeSynced);
            doc["valid"] = clockValid;
            doc["epoch"] = clockValid ? static_cast<uint64_t>(epoch) : 0;
            doc["local"] = clockValid
                               ? NightMare::Time::timestampToDateString(
                                     epoch, NightMare::Time::DateAndTime)
                               : std::string();
            doc["timezone"] = gDeviceIdentity.getTimezone();
            doc["uptime_ms"] = NightMare::Platform::monotonicMillis();
            serializeJson(doc, result.response);
            result.result = true;
        }
    }
    else if (parsedMsg.command == "FS")
    {
        if (parsedMsg.subcommand == "LIST")
        {
            JsonDocument doc;
            JsonArray files = doc["files"].to<JsonArray>();
            listFileTree(files, "", FS_LIST_MAX_DEPTH);
            // ArduinoJson 7 documents have no capacity to overflow, so the
            // ceiling applies to the finished document instead. Building it
            // first cannot run away: the tree is bounded by FS_LIST_MAX_DEPTH
            // and by the size of the filesystem it is listing.
            if (measureJson(doc) > FS_LIST_JSON_CAPACITY)
            {
                result.response = "Too many files to list: the tree exceeds " + std::to_string(FS_LIST_JSON_CAPACITY) + " bytes of JSON.";
                result.result = false;
            }
            else
            {
                std::string resStr = "";
                serializeJson(doc, resStr);
                result.response = resStr;
                result.result = true;
            }
        }
        else if (parsedMsg.subcommand == "READ")
        {
            std::string filename = parsedMsg.args[1];
            if (filename.length() == 0)
            {
                result.response = "No filename provided to READ.";
                result.result = false;
            }
            else
            {
                if (NightMare::Storage::exists(filename))
                {
                    std::string file;
                    if (NightMare::Storage::read(filename, file, SIZE_MAX))
                    {
                        result.response = file;
                        result.result = true;
                    }
                    else
                    {
                        result.response = "Failed to open file '" + filename + "' for reading.";
                        result.result = false;
                    }
                }
                else
                {
                    result.response = "File '" + filename + "' does not exist.";
                    result.result = false;
                }
            }
        }
        else if (parsedMsg.subcommand == "STATUS")
        {
            JsonDocument doc;
            size_t totalBytes = 0, usedBytes = 0;
            NightMare::Storage::info(totalBytes, usedBytes);
            doc["totalBytes"] = totalBytes;
            doc["usedBytes"] = usedBytes;
            doc["usedPercentage"] = totalBytes ? (double)(usedBytes * 100) / (double)totalBytes : 0;
            doc["initialized"] = SystemState.get(SystemFlag::PersistentStorageReady);
            std::string resStr = "";
            serializeJson(doc, resStr);
            result.response = resStr;
            result.result = true;
        }
        else if (parsedMsg.subcommand == "DELETE")
        {
            std::string filename = parsedMsg.args[1];
            if (filename.length() == 0)
            {
                result.response = "No filename provided to DELETE.";
                result.result = false;
            }
            else
            {
                if (NightMare::Storage::exists(filename))
                {
                    if (NightMare::Storage::remove(filename))
                    {
                        result.response = "File '" + filename + "' deleted successfully.";
                        result.result = true;
                    }
                    else
                    {
                        result.response = "Failed to delete file '" + filename + "'.";
                        result.result = false;
                    }
                }
                else
                {
                    result.response = "File '" + filename + "' does not exist.";
                    result.result = false;
                }
            }
        }
        else if (parsedMsg.subcommand == "FORMAT")
        {
            if (parsedMsg.args[1] != "-p")
            {
                result.response = "Filesystem format denied.";
                result.result = false;
            }
            else if (!SystemState.get(SystemFlag::PersistentStorageReady))
            {
                result.response = "Filesystem not mounted.";
                result.result = false;
            }
            else if (NightMare::Storage::format())
            {
                result.response = "Filesystem formatted successfully.";
                result.result = true;
            }
            else
            {
                result.response = "To format the filesystem, use: FS FORMAT CONFIRM";
                result.result = false;
            }
        }
        else
        {
            result.response = "Unknown FS subcommand available: [LIST, DELETE <filename>, READ <filename>, FORMAT].";
            result.result = false;
        }
    }
#if NM_ENABLE_NETWORK || NM_ENABLE_WIFI
    else if (parsedMsg.command == "NETWORK")
    {
        auto finishJson = [&](JsonDocument &doc, bool ok)
        {
            result.result = ok;
            result.response = "";
            serializeJson(doc, result.response);
        };
        auto lifecycleResult = [&](bool ok, const char *reason,
                                   NightMare::ConnectivityState state)
        {
            JsonDocument doc;
            doc["ok"] = ok;
            if (!ok && reason != nullptr)
                doc["reason"] = reason;
            doc["state"] = NightMare::ConnectivityStateName(state);
            finishJson(doc, ok);
        };
#if NM_ENABLE_NETWORK
        auto parseConnection = [](std::string value, NightMare::ConnectionType &connection)
        {
            NightMare::Text::toUpper(value);
            if (value == "MQTT") connection = NightMare::ConnectionType::MQTT;
            else if (value == "ESP_NOW") connection = NightMare::ConnectionType::ESP_NOW;
            else if (value == "TCP") connection = NightMare::ConnectionType::TCP;
            else if (value == "AUTO") connection = NightMare::ConnectionType::AUTO;
            else return false;
            return true;
        };
#endif

        if (parsedMsg.subcommand == "GET" && parsedMsg.argc == 1)
        {
            JsonDocument doc;
#if NM_ENABLE_NETWORK
            JsonObject transport = doc["transport"].to<JsonObject>();
            transport["preferred"] = NightMare::ConnectionTypeName(NightMare::GetPreferredConnection());
            transport["active"] = NightMare::ConnectionTypeName(NightMare::GetActiveConnection());
            transport["state"] = NightMare::ConnectionStateName(NightMare::GetConnectionState());
#endif
            JsonObject radio = doc["wifi_radio"].to<JsonObject>();
#if NM_ENABLE_WIFI_RADIO
            radio["supported"] = NightMare::WiFiRadio_supported();
            radio["enabled"] = NightMare::WiFiRadio_enabled();
            radio["state"] = NightMare::ConnectivityStateName(NightMare::WiFiRadio_state());
#else
            radio["supported"] = false; radio["enabled"] = false; radio["state"] = "STOPPED";
#endif
            JsonObject wifiIp = doc["wifi_ip"].to<JsonObject>();
#if NM_ENABLE_WIFI
            wifiIp["supported"] = true;
            wifiIp["enabled"] = NightMare::WiFiIP_enabled();
            wifiIp["state"] = NightMare::ConnectivityStateName(NightMare::WiFiIP_state());
#else
            wifiIp["supported"] = false; wifiIp["enabled"] = false; wifiIp["state"] = "STOPPED";
#endif
            JsonObject espNow = doc["esp_now"].to<JsonObject>();
#if NM_NETWORK_ESPNOW
            espNow["supported"] = true;
            espNow["enabled"] = NightMare::EspNow_enabled();
            espNow["state"] = NightMare::ConnectivityStateName(NightMare::EspNow_state());
            espNow["gateway_id"] = NightMare::EspNow_state() == NightMare::ConnectivityState::CONNECTED
                                       ? NightMare::EspNowClient::gatewayId()
                                       : std::string();
#else
            espNow["supported"] = false; espNow["enabled"] = false; espNow["state"] = "STOPPED";
#endif
            JsonObject tcp = doc["tcp"].to<JsonObject>();
            tcp["supported"] = NM_NETWORK_TCP != 0;
#if NM_NETWORK_TCP
            tcp["enabled"] = NightMare::Tcp_enabled();
            tcp["state"] = NightMare::ConnectivityStateName(NightMare::Tcp_state());
            tcp["gateway_id"] = NightMare::Tcp_gatewayId();
#else
            tcp["enabled"] = false; tcp["state"] = "STOPPED";
#endif
            JsonObject mqtt = doc["mqtt"].to<JsonObject>();
#if NM_ENABLE_MQTT
            mqtt["supported"] = true;
            mqtt["enabled"] = NightMare::Mqtt_enabled();
            mqtt["profile"] = NightMare::MqttProfileName(NightMare::Mqtt_profile());
            mqtt["state"] = NightMare::ConnectivityStateName(NightMare::Mqtt_state());
#else
            mqtt["supported"] = false; mqtt["enabled"] = false;
            mqtt["profile"] = "MQTT"; mqtt["state"] = "STOPPED";
#endif
            const NightMare::GatewayCandidateStatus candidate = NightMare::GatewayCandidateGet();
            JsonObject gateway = doc["gateway_candidate"].to<JsonObject>();
            gateway["known"] = candidate.known;
            gateway["id"] = candidate.id;
#if NM_ENABLE_MQTT
            gateway["probable"] = NightMare::GatewayCandidateIsProbable(NightMare::Mqtt_profile());
#else
            gateway["probable"] = false;
#endif
            gateway["esp_now_ready"] = candidate.espNowReady;
            gateway["remote_mqtt_ready"] = candidate.remoteMqttReady;
            gateway["local_mqtt_ready"] = candidate.localMqttReady;
            gateway["ssid"] = candidate.ssid;
            gateway["bssid"] = candidate.bssid;
            gateway["channel"] = candidate.channel;
            finishJson(doc, true);
        }
#if NM_ENABLE_WIFI
        else if (parsedMsg.subcommand == "WIFI")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            if (action == "GET")
            {
                JsonDocument doc;
                doc["supported"] = true;
                doc["enabled"] = NightMare::WiFiIP_enabled();
                doc["state"] = NightMare::ConnectivityStateName(NightMare::WiFiIP_state());
                finishJson(doc, true);
            }
            else if (action == "ENABLE")
                lifecycleResult(NightMare::WiFiIP_enable(), "radio_not_ready", NightMare::WiFiIP_state());
            else if (action == "DISABLE")
            {
#if NM_ENABLE_GATEWAY
                // A gateway's Wi-Fi carries its uplink: only the cable may
                // turn it off, since nothing else could turn it back on.
                if (context.msgSource != NM_CMD_SRC_SERIAL)
                    lifecycleResult(false, "serial_only", NightMare::WiFiIP_state());
                else
#endif
                if (
#if NM_ENABLE_MQTT
                    NightMare::Mqtt_enabled()
#else
                    false
#endif
                )
                    lifecycleResult(false, "mqtt_enabled", NightMare::WiFiIP_state());
                else
                    lifecycleResult(NightMare::WiFiIP_disable(), "disable_failed", NightMare::WiFiIP_state());
            }
            else if (action == "IP")
            {
                JsonDocument doc; doc["ok"] = true; doc["ip"] = WiFi_info().ip.c_str(); finishJson(doc, true);
            }
            else if (action == "TXPOWER")
            {
                if (parsedMsg.args[2].length() == 0)
                {
                    JsonDocument doc; doc["ok"] = true; doc["tx_power_dbm"] = WiFi_info().txPowerDbm;
                    finishJson(doc, true);
                }
                else
                {
                    int quarter = 0;
                    if (!parseTxPowerArg(parsedMsg.args[2], quarter))
                    { lifecycleResult(false, "invalid_tx_power", NightMare::WiFiIP_state()); }
                    else
                    {
                    NightMare::WiFiProfile profile = NightMare::WiFiStoredProfile();
                    profile.txPower = quarter;
                        lifecycleResult(NightMare::WiFiApplyProfile(profile), "profile_change_failed", NightMare::WiFiIP_state());
                    }
                }
            }
            else if (action == "SCAN")
            {
                WiFi_scanTick();
                const int count = WiFi_scanCount();
                JsonDocument doc;
                if (!WiFi_scanComplete() && !WiFi_scanInProgress())
                {
                    const bool started = WiFi_startScan();
                    doc["ok"] = started;
                    doc["state"] = started ? "SCANNING" : "ERROR";
                    if (!started) doc["reason"] = "scan_start_failed";
                    finishJson(doc, started);
                }
                else if (WiFi_scanInProgress())
                {
                    doc["ok"] = true; doc["state"] = "SCANNING"; finishJson(doc, true);
                }
                else
                {
                    doc["ok"] = true; doc["state"] = "DONE";
                    JsonArray networks = doc["networks"].to<JsonArray>();
                    for (int i = 0; i < count; ++i)
                    {
                        NightMare::WiFiScanResult scan;
                        if (!WiFi_scanResult(i, scan))
                            continue;
                        JsonObject net = networks.add<JsonObject>();
                        net["ssid"] = scan.ssid.c_str();
                        net["rssi"] = scan.rssi;
                        net["mac"] = scan.bssid.c_str();
                        net["channel"] = scan.channel;
                        net["encryptionType"] = WiFi_getAuthTypeName(scan.authMode);
                    }
                    WiFi_clearScanResults();
                    finishJson(doc, true);
                }
            }
            else if (action == "CHANGE")
            {
                if (parsedMsg.args[2].length() == 0)
                { lifecycleResult(false, "ssid_required", NightMare::WiFiIP_state()); }
                else
                {
                NightMare::WiFiProfile profile = NightMare::WiFiStoredProfile();
                    profile.ssid = parsedMsg.args[2].c_str();
                    profile.password = parsedMsg.args[3].c_str();
                    if (parsedMsg.args[4].length() > 0 && !parseTxPowerArg(parsedMsg.args[4], profile.txPower))
                    { lifecycleResult(false, "invalid_tx_power", NightMare::WiFiIP_state()); }
                    else
                {
                        lifecycleResult(NightMare::WiFiApplyProfile(profile), "profile_change_failed", NightMare::WiFiIP_state());
                    }
                }
            }
            else { JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_wifi_command"; finishJson(doc, false); }
        }
#else
        else if (parsedMsg.subcommand == "WIFI")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            JsonDocument doc;
            if (action == "GET")
            {
                doc["supported"] = false; doc["enabled"] = false; doc["state"] = "STOPPED";
                finishJson(doc, true);
            }
            else
            {
                doc["ok"] = false; doc["reason"] = "unsupported"; finishJson(doc, false);
            }
        }
#endif
        else if (parsedMsg.subcommand == "TCP")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
#if NM_NETWORK_TCP
            if (action == "GET")
            { JsonDocument doc; doc["supported"] = true; doc["enabled"] = NightMare::Tcp_enabled(); doc["state"] = NightMare::ConnectivityStateName(NightMare::Tcp_state()); finishJson(doc, true); }
            else if (action == "ENABLE") lifecycleResult(NightMare::Tcp_enable(), "no_gateway_address", NightMare::Tcp_state());
            else if (action == "DISABLE") lifecycleResult(NightMare::Tcp_disable(), "disable_failed", NightMare::Tcp_state());
            else { JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_tcp_command"; finishJson(doc, false); }
#else
            JsonDocument doc;
            if (action == "GET")
            { doc["supported"] = false; doc["enabled"] = false; doc["state"] = "STOPPED"; finishJson(doc, true); }
            else
            { doc["ok"] = false; doc["reason"] = "unsupported"; finishJson(doc, false); }
#endif
        }
#if NM_NETWORK_ESPNOW
        else if (parsedMsg.subcommand == "ESPNOW")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            if (action == "GET")
            { JsonDocument doc; doc["supported"] = true; doc["enabled"] = NightMare::EspNow_enabled(); doc["state"] = NightMare::ConnectivityStateName(NightMare::EspNow_state()); finishJson(doc, true); }
            else if (action == "ENABLE") lifecycleResult(NightMare::EspNow_enable(), "radio_not_ready", NightMare::EspNow_state());
            else if (action == "DISABLE") lifecycleResult(NightMare::EspNow_disable(), "disable_failed", NightMare::EspNow_state());
            else { JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_espnow_command"; finishJson(doc, false); }
        }
#else
        else if (parsedMsg.subcommand == "ESPNOW")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            JsonDocument doc;
            if (action == "GET")
            { doc["supported"] = false; doc["enabled"] = false; doc["state"] = "STOPPED"; finishJson(doc, true); }
            else
            { doc["ok"] = false; doc["reason"] = "unsupported"; finishJson(doc, false); }
        }
#endif
#if NM_ENABLE_MQTT
        else if (parsedMsg.subcommand == "MQTT")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            if (action == "GET")
            { JsonDocument doc; doc["supported"] = true; doc["enabled"] = NightMare::Mqtt_enabled(); doc["profile"] = NightMare::MqttProfileName(NightMare::Mqtt_profile()); doc["state"] = NightMare::ConnectivityStateName(NightMare::Mqtt_state()); finishJson(doc, true); }
            else if (action == "ENABLE")
            {
                NightMare::MqttProfile profile = NightMare::Mqtt_profile();
                std::string requested = parsedMsg.args[2]; NightMare::Text::toUpper(requested);
                const bool known = requested.length() == 0 || requested == "REMOTE" || requested == "LOCAL";
                if (requested == "REMOTE") profile = NightMare::MqttProfile::REMOTE;
                else if (requested == "LOCAL") profile = NightMare::MqttProfile::LOCAL;
                if (!known)
                    lifecycleResult(false, "invalid_mqtt_profile", NightMare::Mqtt_state());
                else if (!NightMare::Mqtt_profileSupported(profile))
                    lifecycleResult(false, "profile_not_in_creds", NightMare::Mqtt_state());
                else if (!NightMare::WiFiIP_enabled())
                    lifecycleResult(false, "wifi_ip_disabled", NightMare::Mqtt_state());
                else
                    lifecycleResult(NightMare::Mqtt_enable(profile), "enable_failed", NightMare::Mqtt_state());
            }
            else if (action == "DISABLE") lifecycleResult(NightMare::Mqtt_disable(), "disable_failed", NightMare::Mqtt_state());
            else { JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_mqtt_command"; finishJson(doc, false); }
        }
#else
        else if (parsedMsg.subcommand == "MQTT")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            JsonDocument doc;
            if (action == "GET")
            { doc["supported"] = false; doc["enabled"] = false; doc["profile"] = "MQTT"; doc["state"] = "STOPPED"; finishJson(doc, true); }
            else
            { doc["ok"] = false; doc["reason"] = "unsupported"; finishJson(doc, false); }
        }
#endif
#if NM_ENABLE_NETWORK
        else if (parsedMsg.subcommand == "TRANSPORT")
        {
            std::string action = parsedMsg.args[1]; NightMare::Text::toUpper(action);
            if (action == "GET")
            { JsonDocument doc; doc["preferred"] = NightMare::ConnectionTypeName(NightMare::GetPreferredConnection()); doc["active"] = NightMare::ConnectionTypeName(NightMare::GetActiveConnection()); doc["state"] = NightMare::ConnectionStateName(NightMare::GetConnectionState()); finishJson(doc, true); }
            else if (action == "SET")
            {
                NightMare::ConnectionType connection = NightMare::ConnectionType::AUTO;
                const bool known = parseConnection(parsedMsg.args[2], connection);
                JsonDocument doc;
                const bool ok = known && NightMare::SelectConnection(connection);
                doc["ok"] = ok;
                if (!ok) doc["reason"] = known ? "unsupported_transport" : "invalid_transport";
                doc["preferred"] = NightMare::ConnectionTypeName(ok ? connection : NightMare::GetPreferredConnection());
                doc["active"] = NightMare::ConnectionTypeName(NightMare::GetActiveConnection());
                finishJson(doc, ok);
            }
            else { JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_transport_command"; finishJson(doc, false); }
        }
#endif
        else
        {
            JsonDocument doc; doc["ok"] = false; doc["reason"] = "unknown_network_command"; finishJson(doc, false);
        }
    }
#endif

#if NM_ENABLE_HTTP
    else if (parsedMsg.command == "HTTPSERVER")
    {
        if (parsedMsg.subcommand == "PRIORITY")
        {
            bool priority = parsedMsg.args[1] == "1" || parsedMsg.args[1] == "high";
            esp_err_t res = setHttpHighPriority(priority);
            if (res == ESP_OK)
            {
                result.response = "HTTP server priority set to " + std::string(priority ? "HIGH" : "NORMAL") + ".";
                result.result = true;
            }
            else
            {
                result.response = "Failed to set HTTP server priority to " + std::string(priority ? "HIGH" : "NORMAL") + ".";
                result.result = false;
            }
        }
        else if (parsedMsg.subcommand == "STATUS")
        {
            HTTP_Server_State state = getHttpState();
            switch (state)
            {
            case HTTP_STOPPED:
                result.response = "HTTP Server is STOPPED.";
                break;
            case HTTP_RUNNING_NORMAL_PRIORITY:
                result.response = "HTTP Server is RUNNING at NORMAL PRIORITY.";
                break;
            case HTTP_RUNNING_HIGH_PRIORITY:
                result.response = "HTTP Server is RUNNING at HIGH PRIORITY.";
                break;
            default:
                result.response = "HTTP Server state is UNKNOWN.";
                break;
            }
            result.result = true;
        }
        else if (parsedMsg.subcommand == "RESET")
        {
            http_stop();
            if (http_init())
            {
                result.response = "HTTP server reset to NORMAL priority and restarted.";
                result.result = true;
            }
            else
            {
                result.response = "Failed to restart HTTP server.";
                result.result = false;
            }
        }
        else if (parsedMsg.subcommand == "ENABLE")
        {
            bool value = parsedMsg.args[1] == "1" || parsedMsg.args[1] == "true" || parsedMsg.args[1] == "on";
            HTTP_Server_State state = getHttpState();
            if (value && state == HTTP_STOPPED)
            {
                if (http_init())
                {
                    result.response = "HTTP server enabled.";
                }
                else
                {
                    result.response = "Failed to enable HTTP server.";
                }
            }
            else if (!value && state != HTTP_STOPPED)
            {
                http_stop();
                result.response = "HTTP server disabled.";
            }
            else
            {
                result.response = "HTTP server already in the desired state.";
            }
        }
        else
        {
            result.response = "Unknown HTTPSERVER subcommand available: [PRIORITY <high|normal>, STATUS, RESET, ENABLE <1|0>].";
        }
    }
#endif

#if NM_ENABLE_WEBSOCKET
    else if (parsedMsg.command == "WS")
    {
        if (parsedMsg.subcommand == "LIST")
        {
            result.response += "Total WS active clients: " + std::to_string(ws_clients.count) + "\n";
            for (size_t i = 0; i < HTTPD_MAX_OPEN_SOCKETS; i++)
            {
                if (ws_clients.wsList[i].active)
                {
                    result.response += "Client " + std::to_string(i) + ": Socket " +
                                       std::to_string(ws_clients.wsList[i].sockfd) + "\n";
                }
            }
        }
        else
        {
            ws_broadcast(parsedMsg.subcommand.c_str());
            result.response = "Broadcasted: \'";
            result.response += parsedMsg.subcommand;
            result.response += "\' message to all WebSocket clients.";
        }
    }

#endif
    else
    {
        result.result = false;
        prehandled = false;
    }
    // If not handled, pass to resolver
    if (resolveCommand && !prehandled)
    {
        auto res = resolveCommand(parsedMsg);
        result.response = res.response;
        result.result = res.result;
    }
#else
    if (resolveCommand)
        result = resolveCommand(parsedMsg);
#endif


    if (result.response.length() == 0)
    {
        char buffer[256];
        if (result.result)
            snprintf(buffer, sizeof(buffer), "Command \'%s\' executed successfully.", parsedMsg.command.c_str());
        else
            snprintf(buffer, sizeof(buffer), "Command \'%s\' unrecognized.", parsedMsg.command.c_str());
        result.response = std::string(buffer);
    }
    result.context = context;
    return result;
}

#if NM_CONSOLE_SERIAL
#if defined(ARDUINO)
#include <Arduino.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sdkconfig.h>
#if CONFIG_ESP_CONSOLE_UART
#include <driver/uart.h>
#include <driver/uart_vfs.h>
#endif
#endif

/// @brief Polls the console and resolves each complete command line.
/// Arduino frameworks read the Arduino `Serial` object, which is whatever the
/// core routes it to (UART, HWCDC or USB CDC). Otherwise this polls ESP-IDF
/// standard input, and on a UART console first installs that UART's driver
/// (unless the application already did) and routes stdin through it, so input
/// is buffered between calls rather than left to the hardware FIFO.
void NightMareCommand_SerialResolver()
{
    static std::string command;
#if NM_ENABLE_OTA_STREAM
    // Room for an `OTA DATA` line (see Ota::MaxDataLine); the other commands are still held to
    // NM_MAX_MESSAGE_LEN by handleNightMareCommand(), which answers an error for a longer one
    // instead of the silent truncation of a line that overran the buffer.
    constexpr size_t ConsoleLineMax = NightMare::Ota::MaxDataLine > NM_MAX_MESSAGE_LEN
                                          ? NightMare::Ota::MaxDataLine
                                          : NM_MAX_MESSAGE_LEN;
#else
    constexpr size_t ConsoleLineMax = NM_MAX_MESSAGE_LEN;
#endif
#if !defined(ARDUINO)
    static bool configured = false;
    static bool enabled = false;
    if (!configured)
    {
#if CONFIG_ESP_CONSOLE_UART
        // Without a driver, stdin polls the UART's 128-byte hardware FIFO, which
        // a pasted line overruns between ticks. The driver's ISR buffers input
        // instead, and the VFS has to read through it: an installed driver that
        // the VFS does not use drains the FIFO before stdin can see a byte.
        const uart_port_t console = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
        if (!uart_is_driver_installed(console) &&
            uart_driver_install(console, NM_SERIAL_RX_BUFFER, 0, 0, nullptr, 0) != ESP_OK)
            LOG_WARNING("Console", "UART driver unavailable; serial input polls the hardware FIFO");
        if (uart_is_driver_installed(console))
            uart_vfs_dev_use_driver(console);
#endif
        const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
        enabled = flags >= 0 &&
                  fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) == 0;
        configured = true;
    }
    if (!enabled)
        return;
    char next;
    while (read(STDIN_FILENO, &next, 1) == 1)
#else
    // The Arduino core allocates the RX buffer in begin(): until then available() is -1 and
    // nothing is ever read. Start Serial if the application has not.
    static bool started = false;
    if (!started)
    {
        if (!Serial)
        {
            Serial.setRxBufferSize(NM_SERIAL_RX_BUFFER); // only effective before begin()
            Serial.begin(115200);
        }
        started = true;
    }
    while (Serial.available() > 0)
#endif
    {
#if defined(ARDUINO)
        const char next = static_cast<char>(Serial.read());
#endif
        if (next == '\n' || next == '\r')
        {
            NightMare::Text::trim(command);
            if (!command.empty())
            {
                NightMareResults result = handleNightMareCommand(
                    command, NightmareContext(NM_CMD_SRC_SERIAL, "Serial"));
                if (result.context.msgSource != NM_CMD_ANS_DO_NOT_RESPOND)
                    NightMare::ConsoleOut::writeLine(result.response); // one locked write
            }
            command.clear();
            continue;
        }
        if (command.size() < ConsoleLineMax)
            command += next;
    }
}

#endif
#endif // NM_ENABLE_CONSOLE
