// PE header, architecture, FileVersion, and SHA-256 inspection utilities.

#include "pe_info.h"

#include <bcrypt.h>
#include <cstdio>
#include <vector>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "bcrypt.lib")

namespace pe {

std::string FileVersionOf(const std::wstring &path)
{
    DWORD n = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    if (!n)
        return std::string();
    std::vector<char> buf((size_t)n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()))
        return std::string();
    VS_FIXEDFILEINFO *info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (LPVOID *)&info, &len) || !info ||
        len < sizeof(VS_FIXEDFILEINFO))
        return std::string();
    char out[64];
    snprintf(out, sizeof(out), "%u.%u.%u.%u",
             (unsigned)HIWORD(info->dwFileVersionMS),
             (unsigned)LOWORD(info->dwFileVersionMS),
             (unsigned)HIWORD(info->dwFileVersionLS),
             (unsigned)LOWORD(info->dwFileVersionLS));
    return out;
}

std::string Sha256OfFile(const std::wstring &path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::string();

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string result;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
    {
        DWORD obj_len = 0, cb = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&obj_len, sizeof(obj_len), &cb, 0) == 0)
        {
            std::vector<UCHAR> obj(obj_len);
            if (BCryptCreateHash(alg, &hash, obj.data(), obj_len, nullptr, 0, 0) == 0)
            {
                std::vector<UCHAR> buf(65536);
                DWORD read = 0;
                bool ok = true;
                for (;;)
                {
                    if (!ReadFile(h, buf.data(), (DWORD)buf.size(), &read, nullptr))
                    {
                        ok = false;
                        break;
                    }
                    if (read == 0)
                        break;
                    if (BCryptHashData(hash, buf.data(), read, 0) != 0)
                    {
                        ok = false;
                        break;
                    }
                }
                UCHAR digest[32];
                if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0)
                {
                    static const char kHex[] = "0123456789abcdef";
                    result.reserve(64);
                    for (int i = 0; i < 32; ++i)
                    {
                        result.push_back(kHex[(digest[i] >> 4) & 0xF]);
                        result.push_back(kHex[digest[i] & 0xF]);
                    }
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(h);
    return result;
}

bool InspectFile(const std::wstring &path, Info &out)
{
    out = Info{};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    IMAGE_DOS_HEADER dos{};
    DWORD read = 0;
    if (!ReadFile(h, &dos, sizeof(dos), &read, nullptr) || read != sizeof(dos) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER))
    {
        CloseHandle(h);
        return false;
    }

    LARGE_INTEGER pos{};
    pos.QuadPart = dos.e_lfanew;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN))
    {
        CloseHandle(h);
        return false;
    }

    DWORD sig = 0;
    IMAGE_FILE_HEADER fh{};
    if (!ReadFile(h, &sig, sizeof(sig), &read, nullptr) || read != sizeof(sig) ||
        sig != IMAGE_NT_SIGNATURE ||
        !ReadFile(h, &fh, sizeof(fh), &read, nullptr) || read != sizeof(fh))
    {
        CloseHandle(h);
        return false;
    }

    out.timestamp = fh.TimeDateStamp;
    if (fh.Machine == IMAGE_FILE_MACHINE_AMD64)
    {
        IMAGE_OPTIONAL_HEADER64 opt{};
        if (fh.SizeOfOptionalHeader < sizeof(opt) ||
            !ReadFile(h, &opt, sizeof(opt), &read, nullptr) || read != sizeof(opt) ||
            opt.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        {
            CloseHandle(h);
            return false;
        }
        out.bits = 64;
        out.size_of_image = opt.SizeOfImage;
        out.image_base = opt.ImageBase;
        out.valid = true;
    }
    else if (fh.Machine == IMAGE_FILE_MACHINE_I386)
    {
        IMAGE_OPTIONAL_HEADER32 opt{};
        if (fh.SizeOfOptionalHeader < sizeof(opt) ||
            !ReadFile(h, &opt, sizeof(opt), &read, nullptr) || read != sizeof(opt) ||
            opt.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
        {
            CloseHandle(h);
            return false;
        }
        out.bits = 32;
        out.size_of_image = opt.SizeOfImage;
        out.image_base = opt.ImageBase;
        out.valid = true;
    }
    CloseHandle(h);

    if (out.valid)
    {
        out.file_version = FileVersionOf(path);
        out.sha256 = Sha256OfFile(path);
    }
    return out.valid;
}

int ProcessBitness(HANDLE process)
{
    BOOL wow64 = FALSE;
    typedef BOOL(WINAPI *IsWow64Process2Fn)(HANDLE, USHORT *, USHORT *);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto pIsWow64Process2 = k32 ? (IsWow64Process2Fn)GetProcAddress(k32, "IsWow64Process2") : nullptr;
    if (pIsWow64Process2)
    {
        USHORT proc_machine = 0, native_machine = 0;
        if (pIsWow64Process2(process, &proc_machine, &native_machine))
        {
            if (proc_machine == IMAGE_FILE_MACHINE_UNKNOWN)
                return (native_machine == IMAGE_FILE_MACHINE_AMD64 ||
                        native_machine == IMAGE_FILE_MACHINE_ARM64) ? 64 : 32;
            return (proc_machine == IMAGE_FILE_MACHINE_I386) ? 32 : 64;
        }
    }
    if (IsWow64Process(process, &wow64))
        return wow64 ? 32 : 64;
    return 0;
}

} // namespace pe
