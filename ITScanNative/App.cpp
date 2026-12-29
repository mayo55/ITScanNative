#include "Scan.h"
#include "resource.h"
#include <objidl.h>
#include <gdiplus.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwchar>
#include <exception>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
const wchar_t* formats[] = {L"PNG", L"BMP", L"JPEG"};
const wchar_t* extensions[] = {L".png", L".bmp", L".jpg"};
const std::wstring counterLimit = L"79228162514264337593543950335";

std::wstring text(HWND window, int id) {
    HWND edit = GetDlgItem(window, id);
    int length = GetWindowTextLengthW(edit);
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    value.resize(GetWindowTextW(edit, value.data(), length + 1));
    return value;
}

bool decimal(const std::wstring& value) {
    return !value.empty() && value.find_first_not_of(L"0123456789") == std::wstring::npos;
}

std::wstring trimZero(const std::wstring& value) {
    size_t first = value.find_first_not_of(L'0');
    return first == std::wstring::npos ? L"0" : value.substr(first);
}

bool validCounter(const std::wstring& value) {
    return decimal(value) && (value.size() < counterLimit.size() ||
                              (value.size() == counterLimit.size() && value <= counterLimit));
}

std::wstring stepCounter(std::wstring value, bool increase) {
    if ((increase && value == counterLimit) || (!increase && value == L"0")) return value;
    for (auto it = value.rbegin(); it != value.rend(); ++it) {
        if (increase ? *it != L'9' : *it != L'0') {
            *it += increase ? 1 : -1;
            return trimZero(value);
        }
        *it = increase ? L'0' : L'9';
    }
    return L"1" + value;
}

int number(const std::wstring& value, int minimum, int maximum, int fallback) {
    if (value.size() > 3 || !decimal(value)) return fallback;
    int n = _wtoi(value.c_str());
    return n >= minimum && n <= maximum ? n : fallback;
}

struct Options {
    std::wstring folder = L"C:\\Scan", counter = L"1";
    int digits = 6, format = 0, rotation = 0, quality = 90;
    Source source;
    RECT position{};
    bool hasPosition = false;
    fs::path ini;

    std::wstring read(const wchar_t* key, const wchar_t* fallback) const {
        std::wstring value(32768, L'\0');
        DWORD n = GetPrivateProfileStringW(L"ITScan", key, fallback, value.data(), static_cast<DWORD>(value.size()), ini.c_str());
        value.resize(n);
        return value;
    }

    void load() {
        wchar_t local[32768];
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, ARRAYSIZE(local));
        if (!n || n >= ARRAYSIZE(local)) throw ScanError{L"ユーザー設定の保存先を取得できません。"};
        ini = fs::path(local) / L"ITScanNative" / (std::wstring(appName) + L".ini");
        folder = read(L"Folder", folder.c_str());
        counter = read(L"Counter", L"1");
        counter = validCounter(counter) ? trimZero(counter) : L"1";
        digits = number(read(L"Digits", L"6"), 1, 29, 6);
        format = number(read(L"Format", L"0"), 0, 2, 0);
        rotation = number(read(L"Rotation", L"0"), 0, 3, 0);
        quality = number(read(L"Quality", L"90"), 0, 100, 90);
        source.name = read(L"Source", L"");
#ifdef _WIN64
        source.bridge = !source.name.empty() && read(L"Bridge32", L"0") == L"1";
        source.legacy = source.bridge && read(L"Legacy", L"0") == L"1";
#else
        source.legacy = read(L"Legacy", L"0") == L"1";
#endif
        auto pos = read(L"Position", L"");
        hasPosition = swscanf_s(pos.c_str(), L"%ld,%ld", &position.left, &position.top) == 2;
    }

    void writeValue(const wchar_t* key, const std::wstring& value) const {
        if (!WritePrivateProfileStringW(L"ITScan", key, value.c_str(), ini.c_str()))
            throw ScanError{L"設定を保存できません。\n" + ini.wstring()};
    }

    void save() const {
        fs::create_directories(ini.parent_path());
        HANDLE file = CreateFileW(ini.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            const WORD bom = 0xfeff;
            DWORD written;
            BOOL ok = WriteFile(file, &bom, sizeof(bom), &written, nullptr);
            CloseHandle(file);
            if (!ok || written != sizeof(bom)) throw ScanError{L"設定ファイルを初期化できません。"};
        } else if (GetLastError() != ERROR_FILE_EXISTS) {
            throw ScanError{L"設定ファイルを開けません。\n" + ini.wstring()};
        }
        writeValue(L"Folder", folder);
        writeValue(L"Counter", counter);
        writeValue(L"Digits", std::to_wstring(digits));
        writeValue(L"Format", std::to_wstring(format));
        writeValue(L"Rotation", std::to_wstring(rotation));
        writeValue(L"Quality", std::to_wstring(quality));
        writeValue(L"Source", source.name);
#ifdef _WIN64
        writeValue(L"Bridge32", source.bridge ? L"1" : L"0");
#endif
        writeValue(L"Legacy", source.legacy ? L"1" : L"0");
        if (hasPosition) writeValue(L"Position", std::to_wstring(position.left) + L"," + std::to_wstring(position.top));
    }
};

std::wstring label(const Source& item) {
    if (item.name.empty()) return L"自動選択";
#ifdef _WIN64
    if (!item.bridge) return item.name + L"（64ビット）";
    return item.name + (item.legacy ? L"（32ビット・従来のTWAIN）" : L"（32ビット・TWAIN DSM）");
#else
    return item.name + (item.legacy ? L"（従来のTWAIN）" : L"（TWAIN DSM）");
#endif
}

struct SourceList {
    std::vector<Source> items;
    Source selected;
    std::wstring warning;
};

INT_PTR CALLBACK sourceDialog(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        auto& data = *reinterpret_cast<SourceList*>(lp);
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        int index = 0;
        for (size_t i = 0; i < data.items.size(); ++i) {
            const auto& item = data.items[i];
            auto title = label(item);
            SendDlgItemMessageW(dlg, IDC_LIST, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(title.c_str()));
            if (data.selected.name == item.name && data.selected.legacy == item.legacy &&
                data.selected.bridge == item.bridge) index = static_cast<int>(i);
        }
        SendDlgItemMessageW(dlg, IDC_LIST, LB_SETCURSEL, index, 0);
        SetDlgItemTextW(dlg, IDC_WARNING, data.warning.c_str());
        return TRUE;
    }
    if (msg == WM_COMMAND) {
        int id = LOWORD(wp);
        if (id == IDOK || (id == IDC_LIST && HIWORD(wp) == LBN_DBLCLK)) {
            auto& data = *reinterpret_cast<SourceList*>(GetWindowLongPtrW(dlg, DWLP_USER));
            auto index = SendDlgItemMessageW(dlg, IDC_LIST, LB_GETCURSEL, 0, 0);
            if (index != LB_ERR) data.selected = data.items[static_cast<size_t>(index)];
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (id == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
    }
    return FALSE;
}

INT_PTR CALLBACK settingsDialog(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        auto& opts = *reinterpret_cast<Options*>(lp);
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        for (auto angle : {L"0°", L"90°", L"180°", L"270°"})
            SendDlgItemMessageW(dlg, IDC_ROTATE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(angle));
        SendDlgItemMessageW(dlg, IDC_ROTATE, CB_SETCURSEL, opts.rotation, 0);
        SendDlgItemMessageW(dlg, IDC_QUALITY, EM_SETLIMITTEXT, 3, 0);
        SetDlgItemInt(dlg, IDC_QUALITY, opts.quality, FALSE);
        return TRUE;
    }
    if (msg == WM_COMMAND) {
        if (LOWORD(wp) == IDOK) {
            auto& opts = *reinterpret_cast<Options*>(GetWindowLongPtrW(dlg, DWLP_USER));
            int quality = number(text(dlg, IDC_QUALITY), 0, 100, -1);
            if (quality < 0) {
                MessageBoxW(dlg, L"JPEG品質は0～100の整数で指定してください。", appName, MB_ICONWARNING);
                return TRUE;
            }
            opts.quality = quality;
            opts.rotation = static_cast<int>(SendDlgItemMessageW(dlg, IDC_ROTATE, CB_GETCURSEL, 0, 0));
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
    }
    return FALSE;
}

void browse(HWND dlg) {
    ComPtr<IFileOpenDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker))))
        throw ScanError{L"フォルダー選択画面を開けません。"};
    DWORD flags = 0;
    picker->GetOptions(&flags);
    picker->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    picker->SetTitle(L"保存先フォルダーを選択してください");
    ComPtr<IShellItem> start;
    if (SUCCEEDED(SHCreateItemFromParsingName(text(dlg, IDC_FOLDER).c_str(), nullptr, IID_PPV_ARGS(&start))))
        picker->SetFolder(start.Get());
    HRESULT result = picker->Show(dlg);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
    ComPtr<IShellItem> folder;
    PWSTR path = nullptr;
    if (FAILED(result) || FAILED(picker->GetResult(&folder)) || FAILED(folder->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        throw ScanError{L"保存先フォルダーを選択できません。"};
    SetDlgItemTextW(dlg, IDC_FOLDER, path);
    CoTaskMemFree(path);
}

class App {
    HWND window{};
    HINSTANCE instance;
    Options opts;
    bool ready = false, busy = false, closing = false;

    bool readFields() {
        opts.folder = text(window, IDC_FOLDER);
        auto counter = text(window, IDC_COUNTER);
        int digits = number(text(window, IDC_DIGITS), 1, 29, 0);
        int format = static_cast<int>(SendDlgItemMessageW(window, IDC_FORMAT, CB_GETCURSEL, 0, 0));
        if (validCounter(counter)) opts.counter = trimZero(counter);
        if (digits) opts.digits = digits;
        if (format >= 0 && format <= 2) opts.format = format;
        return !opts.folder.empty() && validCounter(counter) && digits && format >= 0 && format <= 2;
    }

    fs::path output() const {
        auto filename = std::wstring(opts.digits, L'0') + opts.counter;
        return fs::path(opts.folder) / (filename.substr(filename.size() - opts.digits) + extensions[opts.format]);
    }

    void preview() {
        bool valid = readFields();
        SetDlgItemTextW(window, IDC_OUTPUT, valid ? output().c_str() : L"");
    }

    void checkDestination(const fs::path& file) {
        if (opts.counter == counterLimit) throw ScanError{L"連番が上限に達しました。カウンタを変更してください。"};
        if (fs::exists(file)) throw ScanError{L"同名の画像があります。カウンタか保存先を変更してください。\n" + file.wstring()};
    }

    void runScan() {
        if (!readFields()) throw ScanError{L"保存先、カウンタ、桁数（1～29）を確認してください。"};
        const auto folder = fs::absolute(opts.folder);
        if (!fs::exists(folder)) {
            if (MessageBoxW(window, (folder.wstring() + L" を作成しますか？").c_str(),
                            L"フォルダー作成", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
            fs::create_directories(folder);
        }
        if (!fs::is_directory(folder)) throw ScanError{L"保存先にフォルダーを指定してください。"};
        checkDestination(folder / output().filename());
        opts.save();
        scan(window, opts.source, closing, [&](HGLOBAL dib) {
            auto file = folder / output().filename();
            checkDestination(file);
            saveImage(dib, file, static_cast<Format>(opts.format), opts.rotation * 90, opts.quality);
            opts.counter = stepCounter(opts.counter, true);
            SetDlgItemTextW(window, IDC_COUNTER, opts.counter.c_str());
            SetDlgItemTextW(window, IDC_OUTPUT, output().c_str());
            opts.writeValue(L"Counter", opts.counter);
        });
    }

    void selectSource() {
        SourceList data;
        data.selected = opts.source;
        data.items = listSources(window, data.warning, closing);
        if (data.items.empty()) {
            if (!data.warning.empty()) data.warning += L"\n";
            data.warning += sizeof(void*) == 8 ? L"TWAINスキャナーが見つかりません。" :
                                                L"32ビットのTWAINスキャナーが見つかりません。";
        }
        data.items.insert(data.items.begin(), Source{});
        if (!closing && DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SOURCES), window, sourceDialog,
                                        reinterpret_cast<LPARAM>(&data)) == IDOK) {
            opts.source = data.selected;
            SetDlgItemTextW(window, IDC_SELECTED, label(opts.source).c_str());
            opts.save();
        }
    }

    void fieldsEnabled(bool enabled) {
        for (int id : {IDC_SCAN, IDC_SOURCE, IDC_SETTINGS, IDC_FOLDER, IDC_BROWSE,
                       IDC_COUNTER, IDC_COUNTER_SPIN, IDC_DIGITS, IDC_DIGITS_SPIN, IDC_FORMAT})
            EnableWindow(GetDlgItem(window, id), enabled);
    }

    void close() {
        if (!IsIconic(window)) { GetWindowRect(window, &opts.position); opts.hasPosition = true; }
        readFields();
        try { opts.save(); }
        catch (const ScanError& error) { MessageBoxW(window, error.message.c_str(), appName, MB_ICONWARNING); }
        catch (const fs::filesystem_error&) { MessageBoxW(window, L"設定を保存できませんでした。", appName, MB_ICONWARNING); }
        EndDialog(window, 0);
    }

public:
    explicit App(HINSTANCE module) : instance(module) {}
    void init(HWND dlg) {
        window = dlg;
        opts.load();
        SetWindowTextW(window, appName);
        SendDlgItemMessageW(window, IDC_COUNTER, EM_SETLIMITTEXT, 29, 0);
        SendDlgItemMessageW(window, IDC_DIGITS, EM_SETLIMITTEXT, 2, 0);
        SetDlgItemTextW(window, IDC_FOLDER, opts.folder.c_str());
        SetDlgItemTextW(window, IDC_COUNTER, opts.counter.c_str());
        SetDlgItemInt(window, IDC_DIGITS, opts.digits, FALSE);
        for (auto format : formats) SendDlgItemMessageW(window, IDC_FORMAT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(format));
        SendDlgItemMessageW(window, IDC_FORMAT, CB_SETCURSEL, opts.format, 0);
        SetDlgItemTextW(window, IDC_SELECTED, label(opts.source).c_str());
        if (opts.hasPosition && MonitorFromPoint({opts.position.left, opts.position.top}, MONITOR_DEFAULTTONULL))
            SetWindowPos(window, nullptr, opts.position.left, opts.position.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        ready = true;
        preview();
        SetFocus(GetDlgItem(window, IDC_SCAN));
    }

    INT_PTR handle(UINT msg, WPARAM wp, LPARAM lp) {
        if (!ready) return FALSE;
        int id = LOWORD(wp);
        if (msg == WM_CLOSE || (msg == WM_COMMAND && id == IDCANCEL)) {
            if (busy) { closing = true; PostMessageW(window, WM_NULL, 0, 0); }
            else close();
            return TRUE;
        }
        if (busy) return FALSE;
        if (msg == WM_NOTIFY) {
            auto hdr = reinterpret_cast<NMHDR*>(lp);
            if (hdr->code == UDN_DELTAPOS) {
                auto delta = reinterpret_cast<NMUPDOWN*>(lp);
                if (hdr->idFrom == IDC_COUNTER_SPIN && validCounter(text(window, IDC_COUNTER))) {
                    auto value = stepCounter(trimZero(text(window, IDC_COUNTER)), delta->iDelta < 0);
                    SetDlgItemTextW(window, IDC_COUNTER, value.c_str());
                } else if (hdr->idFrom == IDC_DIGITS_SPIN) {
                    int value = number(text(window, IDC_DIGITS), 1, 29, 6);
                    SetDlgItemInt(window, IDC_DIGITS, std::clamp(value - delta->iDelta, 1, 29), FALSE);
                }
                SetWindowLongPtrW(window, DWLP_MSGRESULT, TRUE);
                return TRUE;
            }
        }
        if (msg != WM_COMMAND) return FALSE;
        if ((HIWORD(wp) == EN_CHANGE && (id == IDC_FOLDER || id == IDC_COUNTER || id == IDC_DIGITS)) ||
            (HIWORD(wp) == CBN_SELCHANGE && id == IDC_FORMAT)) { preview(); return TRUE; }
        if (HIWORD(wp) != BN_CLICKED) return FALSE;
        if (id == IDC_BROWSE) { browse(window); return TRUE; }
        if (id == IDC_SETTINGS) {
            if (DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETTINGS), window, settingsDialog,
                                reinterpret_cast<LPARAM>(&opts)) == IDOK) opts.save();
            return TRUE;
        }
        if (id != IDC_SCAN && id != IDC_SOURCE) return FALSE;
        busy = true;
        fieldsEnabled(false);
        std::exception_ptr failure;
        try { if (id == IDC_SCAN) runScan(); else selectSource(); } catch (...) { failure = std::current_exception(); }
        busy = false;
        fieldsEnabled(true);
        EnableWindow(window, TRUE);
        SetFocus(GetDlgItem(window, IDC_SCAN));
        if (closing) close();
        else if (failure) std::rethrow_exception(failure);
        return TRUE;
    }
};

INT_PTR CALLBACK mainDialog(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    try {
        if (msg == WM_INITDIALOG) {
            SetWindowLongPtrW(window, DWLP_USER, lp);
            reinterpret_cast<App*>(lp)->init(window);
            return FALSE;
        }
        auto app = reinterpret_cast<App*>(GetWindowLongPtrW(window, DWLP_USER));
        return app ? app->handle(msg, wp, lp) : FALSE;
    } catch (const ScanError& error) {
        MessageBoxW(window, error.message.c_str(), appName, MB_ICONWARNING);
    } catch (const fs::filesystem_error& error) {
        auto message = L"フォルダーまたはファイルを操作できません（" + std::to_wstring(error.code().value()) + L"）。\n" + error.path1().wstring();
        MessageBoxW(window, message.c_str(), appName, MB_ICONERROR);
    } catch (const std::exception&) {
        MessageBoxW(window, L"処理に必要なリソースを確保できません。", appName, MB_ICONERROR);
    }
    if (msg == WM_INITDIALOG) EndDialog(window, 1);
    return TRUE;
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int) {
    if (FAILED(OleInitialize(nullptr))) return 1;
#ifndef _WIN64
    if (wcsncmp(args, L"--bridge ", 9) == 0) {
        int status = runHost(args + 9);
        OleUninitialize();
        return status;
    }
#else
    (void)args;
#endif
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_UPDOWN_CLASS};
    InitCommonControlsEx(&controls);
    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) { OleUninitialize(); return 1; }
    App app(instance);
    auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_MAIN), nullptr, mainDialog, reinterpret_cast<LPARAM>(&app));
    Gdiplus::GdiplusShutdown(token);
    OleUninitialize();
    return result == 0 ? 0 : 1;
}
