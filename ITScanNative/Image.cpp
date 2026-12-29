#include "Scan.h"
#include <objidl.h>
#include <gdiplus.h>
#include <wrl/client.h>
#include <cstdint>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
class LockedDib {
    HGLOBAL handle;
public:
    const BYTE* bytes;
    explicit LockedDib(HGLOBAL block) : handle(block), bytes(static_cast<const BYTE*>(GlobalLock(block))) {
        if (!bytes) throw ScanError{L"受信画像のメモリを開けません。"};
    }
    ~LockedDib() { GlobalUnlock(handle); }
};

ComPtr<IStream> bitmapStream(HGLOBAL handle) {
    const auto size = GlobalSize(handle);
    if (size < sizeof(BITMAPINFOHEADER) || size > MAXDWORD - sizeof(BITMAPFILEHEADER))
        throw ScanError{L"受信画像のサイズが不正です。"};
    LockedDib dib(handle);
    BITMAPINFOHEADER info;
    memcpy(&info, dib.bytes, sizeof(info));
    if (info.biSize < sizeof(info) || info.biWidth <= 0 || !info.biHeight || info.biPlanes != 1)
        throw ScanError{L"受信画像のヘッダーが不正です。"};
    uint64_t colors = info.biClrUsed;
    if (!colors && info.biBitCount >= 1 && info.biBitCount <= 8) colors = uint64_t{1} << info.biBitCount;
    uint64_t offset = info.biSize + colors * sizeof(RGBQUAD);
    if (info.biSize == sizeof(info) && (info.biCompression == BI_BITFIELDS || info.biCompression == 6))
        offset += info.biCompression == BI_BITFIELDS ? 12 : 16;
    if (offset >= size) throw ScanError{L"受信画像の画素位置が不正です。"};
    if (info.biCompression == BI_RGB || info.biCompression == BI_BITFIELDS || info.biCompression == 6) {
        uint64_t stride = ((uint64_t(info.biWidth) * info.biBitCount + 31) / 32) * 4;
        if (!stride || stride > (size - offset) / std::abs(int64_t(info.biHeight)))
            throw ScanError{L"スキャナーから受信した画素データが不足しています。"};
    }
    BITMAPFILEHEADER header{};
    header.bfType = 0x4d42;
    header.bfSize = static_cast<DWORD>(sizeof(header) + size);
    header.bfOffBits = static_cast<DWORD>(sizeof(header) + offset);
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(stream->Write(&header, sizeof(header), nullptr)) ||
        FAILED(stream->Write(dib.bytes, static_cast<ULONG>(size), nullptr)) ||
        FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr)))
        throw ScanError{L"受信画像をデコードするためのメモリが不足しています。"};
    return stream;
}

CLSID encoderFor(Format format) {
    const wchar_t* mime = format == Format::Jpeg ? L"image/jpeg" :
                          format == Format::Bmp ? L"image/bmp" : L"image/png";
    UINT count = 0, size = 0;
    if (Gdiplus::GetImageEncodersSize(&count, &size) == Gdiplus::Ok && size) {
        std::vector<BYTE> buffer(size);
        auto encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
        if (Gdiplus::GetImageEncoders(count, size, encoders) == Gdiplus::Ok)
            for (UINT i = 0; i < count; ++i)
                if (wcscmp(encoders[i].MimeType, mime) == 0) return encoders[i].Clsid;
    }
    throw ScanError{L"画像エンコーダーを取得できません。"};
}

class TempImage {
public:
    fs::path path;
    explicit TempImage(const fs::path& folder) {
        GUID guid{};
        wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, name, ARRAYSIZE(name)))
            throw ScanError{L"一時ファイル名を生成できません。"};
        path = folder / (std::wstring(name) + L".tmp");
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) throw ScanError{L"保存先に一時ファイルを作成できません。\n" + folder.wstring()};
        CloseHandle(file);
    }
    ~TempImage() { if (!path.empty()) DeleteFileW(path.c_str()); }
};
}

void saveImage(HGLOBAL dib, const fs::path& destination, Format format, unsigned rotation, unsigned quality) {
    auto stream = bitmapStream(dib);
    Gdiplus::Bitmap bitmap(stream.Get());
    if (bitmap.GetLastStatus() != Gdiplus::Ok) throw ScanError{L"受信画像を読み込めません。"};
    if (rotation && bitmap.RotateFlip(static_cast<Gdiplus::RotateFlipType>(rotation / 90)) != Gdiplus::Ok)
        throw ScanError{L"受信画像を回転できません。"};

    auto encoder = encoderFor(format);
    Gdiplus::EncoderParameters params{};
    params.Count = 1;
    params.Parameter[0] = {Gdiplus::EncoderQuality, 1, Gdiplus::EncoderParameterValueTypeLong, &quality};
    TempImage temporary(destination.parent_path());
    if (bitmap.Save(temporary.path.c_str(), &encoder, format == Format::Jpeg ? &params : nullptr) != Gdiplus::Ok)
        throw ScanError{L"画像を書き込めません。保存先の空き容量を確認してください。"};
    if (!MoveFileExW(temporary.path.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DWORD code = GetLastError();
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS)
            throw ScanError{L"同名の画像があります。カウンタか保存先を変更してください。\n" + destination.wstring()};
        throw ScanError{L"画像を保存できません（" + std::to_wstring(code) + L"）。\n" + destination.wstring()};
    }
    temporary.path.clear();
}
