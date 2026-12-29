#pragma once
#include <windows.h>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#ifdef _WIN64
inline constexpr auto appName = L"ITScan64";
#else
inline constexpr auto appName = L"ITScan32";
#endif

struct Source {
    std::wstring name;        // Empty selects the default scanner.
    bool legacy = false;
    bool bridge = false;
};

struct ScanError {
    std::wstring message;
};

std::vector<Source> listSources(HWND owner, std::wstring& warning, const bool& closing);
#ifdef _WIN64
void bridge32(HWND owner, const Source& selection, const bool& closing,
              const std::function<void(HGLOBAL)>& savePage,
              std::vector<Source>* sources = nullptr);
#else
int runHost(const wchar_t* args);
#endif
void scan(HWND owner, const Source& selection, const bool& closing,
          const std::function<void(HGLOBAL)>& savePage);

enum class Format { Png, Bmp, Jpeg };
void saveImage(HGLOBAL dib, const std::filesystem::path& destination,
               Format format, unsigned rotation, unsigned quality);
