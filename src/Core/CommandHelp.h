#pragma once
#include <string>

/// @brief Adds a line to what HELP answers, for a command the application's
/// resolver takes. Call it once per command, at setup.
/// @param usage The command as typed, e.g. `PUMP ON|OFF`.
/// @param description What it does, in a few words.
/// @return False when not added: empty usage, or the usage is already listed.
bool addCommandHelp(const std::string &usage, const std::string &description = std::string());

/// @brief What HELP answers: the commands compiled into this build, then the
/// lines the application added.
std::string commandHelpText();
