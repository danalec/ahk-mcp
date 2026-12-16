// PE header, architecture, FileVersion, and SHA-256 inspection utilities.

#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace pe {

struct Info {
    bool valid = false;
    int bits = 0; // 64 or 32
    uint32_t timestamp = 0;
    uint32_t size_of_image = 0;
    uint64_t image_base = 0;
    std::string file_version;
    std::string sha256;
};

bool InspectFile(const std::wstring &path, Info &out);
std::string FileVersionOf(const std::wstring &path);
std::string Sha256OfFile(const std::wstring &path);
int ProcessBitness(HANDLE process);

} // namespace pe
