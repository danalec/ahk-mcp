// Multi-line AutoHotkey error/warning parser and fault-code helpers.
// Built from the exact invariants verified in ahk-headless.

#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace errparse {

struct ParsedMessage {
    bool is_warning = false;
    int line = 0;
    std::string file;
    std::string message;
    std::string specifically;
    std::string raw;
};

struct LoadError {
    bool found = false;
    std::string message;
    std::string specifically;
    int line = 0;
    std::vector<std::string> warnings;
};

// Splits stderr/dialog output into complete multi-line " : ==> " messages.
std::vector<std::string> MessagesOf(const std::string &err);

// Parses one message into structured fields.
ParsedMessage ParseSingle(const std::string &whole);

// Extracts all warnings and the first non-warning error.
LoadError ParseStderr(const std::string &err);

// Computes 1-based column of `specifically` on `line` of `source` (0 if unknown / line <= 0).
int ColumnOf(const std::string &source, int line, const std::string &specifically);

// True when exit_code is an NTSTATUS exception / fault (e.g., 0xC0000005).
bool DiedOfAFault(DWORD code);

// Formats exit code as "0xXXXXXXXX".
std::string CodeOf(DWORD code);

// Formats an intercepted Win32 dialog text into "<script> (<line>) : ==> <msg>".
std::string FormatDialogAsStderr(const std::wstring &dialog_text, const std::wstring &script_path);

} // namespace errparse
