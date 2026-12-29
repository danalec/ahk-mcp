// Multi-line AutoHotkey error/warning parser and fault-code helpers.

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

std::vector<std::string> MessagesOf(const std::string &err);
ParsedMessage ParseSingle(const std::string &whole);
LoadError ParseStderr(const std::string &err);
int ColumnOf(const std::string &source, int line, const std::string &specifically);
bool DiedOfAFault(DWORD code);
std::string CodeOf(DWORD code);
std::string FormatDialogAsStderr(const std::wstring &dialog_text, const std::wstring &script_path);

} // namespace errparse
