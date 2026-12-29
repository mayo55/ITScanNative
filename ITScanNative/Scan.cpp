#include "Scan.h"
#include "include/twain.h"
#include <algorithm>
#include <cstring>
#include <memory>

namespace {
#ifdef _WIN64
constexpr bool managers[] = {false};
#else
constexpr bool managers[] = {false, true};
#endif

std::wstring managerName(bool legacy) {
    return legacy ? L"従来のTWAIN" : L"TWAIN DSM";
}

std::filesystem::path managerPath(bool legacy) {
    wchar_t path[32768];
#ifndef _WIN64
    if (legacy) {
        if (!GetWindowsDirectoryW(path, ARRAYSIZE(path))) throw ScanError{L"Windowsフォルダーを取得できません。"};
        return std::filesystem::path(path) / L"twain_32.dll";
    }
#else
    (void)legacy;
#endif
    DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) throw ScanError{L"アプリケーションの場所を取得できません。"};
    return std::filesystem::path(path).parent_path() / L"TWAINDSM.dll";
}

std::wstring sourceName(const TW_IDENTITY& source) {
    int n = static_cast<int>(strnlen_s(source.ProductName, sizeof(source.ProductName)));
    wchar_t buffer[sizeof(source.ProductName)]{};
    int length = MultiByteToWideChar(CP_ACP, 0, source.ProductName, n, buffer, ARRAYSIZE(buffer));
    return std::wstring(buffer, length);
}

struct FreeGlobal {
    void operator()(void* data) const { GlobalFree(data); }
};
using GlobalBlock = std::unique_ptr<void, FreeGlobal>;

class Session {
    HWND owner;
    HMODULE module = nullptr;
    DSMENTRYPROC entry = nullptr;
    TW_IDENTITY app{}, source{};
    TW_USERINTERFACE ui{};
    // TWAIN states: 2 = loaded, 3 = manager open, 4 = source open,
    // 5 = source enabled, 6 = transfer ready, 7 = transfer in progress.
    int state = 2;

    TW_UINT16 control(TW_UINT16 type, TW_UINT16 message, void* data) {
        return entry(&app, state >= 4 && type != DAT_IDENTITY && type != DAT_PARENT ? &source : nullptr,
                     DG_CONTROL, type, message, data);
    }

    void check(TW_UINT16 rc, const wchar_t* operation) {
        if (rc == TWRC_SUCCESS) return;
        TW_STATUS status{};
        std::wstring detail = L"RC=" + std::to_wstring(rc);
        if (control(DAT_STATUS, MSG_GET, &status) == TWRC_SUCCESS)
            detail += L", CC=" + std::to_wstring(status.ConditionCode);
        throw ScanError{std::wstring(operation) + L"に失敗しました（" + detail + L"）。"};
    }

    TW_UINT16 setCapability(TW_UINT16 id, TW_UINT16 type, TW_UINT32 value) {
        GlobalBlock block(GlobalAlloc(GHND, sizeof(TW_ONEVALUE)));
        auto item = static_cast<TW_ONEVALUE*>(GlobalLock(block.get()));
        if (!item) throw ScanError{L"スキャナー設定用メモリを確保できません。"};
        item->ItemType = type;
        item->Item = value;
        GlobalUnlock(block.get());
        TW_CAPABILITY cap{id, TWON_ONEVALUE, block.get()};
        return control(DAT_CAPABILITY, MSG_SET, &cap);
    }

    bool nativeTransferSelected() {
        TW_CAPABILITY cap{ICAP_XFERMECH, TWON_DONTCARE16, nullptr};
        auto rc = control(DAT_CAPABILITY, MSG_GETCURRENT, &cap);
        GlobalBlock block(cap.hContainer);
        if (rc != TWRC_SUCCESS || cap.ConType != TWON_ONEVALUE || !block) return false;
        auto item = static_cast<TW_ONEVALUE*>(GlobalLock(block.get()));
        if (!item) return false;
        bool native = item->ItemType == TWTY_UINT16 && LOWORD(item->Item) == TWSX_NATIVE;
        GlobalUnlock(block.get());
        return native;
    }

    TW_UINT16 endPage() {
        TW_PENDINGXFERS pending{};
        check(control(DAT_PENDINGXFERS, MSG_ENDXFER, &pending), L"転送の完了");
        state = pending.Count ? 6 : 5;
        return pending.Count;
    }

    void transfer(const bool& closing, const std::function<void(HGLOBAL)>& savePage) {
        state = 6;
        while (!closing && state == 6) {
            TW_HANDLE handle = nullptr;
            auto rc = entry(&app, &source, DG_IMAGE, DAT_IMAGENATIVEXFER, MSG_GET, &handle);
            GlobalBlock image(handle);
            if (rc != TWRC_XFERDONE && rc != TWRC_CANCEL) {
                if (rc == TWRC_SUCCESS) throw ScanError{L"スキャナーが画像転送を完了しませんでした。"};
                check(rc, L"画像の取り込み");
            }
            state = 7;
            if (rc == TWRC_XFERDONE) {
                if (!image) throw ScanError{L"スキャナーから画像を受信できませんでした。"};
                savePage(image.get());
            }
            endPage();
            if (rc == TWRC_CANCEL && state == 6) {
                // Discard the rest of this batch before accepting another scan.
                TW_PENDINGXFERS pending{};
                check(control(DAT_PENDINGXFERS, MSG_RESET, &pending), L"残りの転送の取り消し");
                state = 5;
            }
        }
    }

public:
    Session(HWND window) : owner(window) {}
    Session(const Session&) = delete;
    ~Session() {
        if (state == 7) {
            TW_PENDINGXFERS pending{};
            if (control(DAT_PENDINGXFERS, MSG_ENDXFER, &pending) == TWRC_SUCCESS)
                state = pending.Count ? 6 : 5;
        }
        if (state >= 6) {
            TW_PENDINGXFERS pending{};
            control(DAT_PENDINGXFERS, MSG_RESET, &pending);
        }
        if (state >= 5) control(DAT_USERINTERFACE, MSG_DISABLEDS, &ui);
        if (state >= 4) control(DAT_IDENTITY, MSG_CLOSEDS, &source);
        if (state >= 3) control(DAT_PARENT, MSG_CLOSEDSM, &owner);
        if (module) FreeLibrary(module);
    }

    void open(bool legacy) {
        auto path = managerPath(legacy);
        module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) throw ScanError{path.wstring() + L" を読み込めません。"};
        FARPROC proc = GetProcAddress(module, "DSM_Entry");
        if (!proc && legacy) proc = GetProcAddress(module, MAKEINTRESOURCEA(1));
        static_assert(sizeof(proc) == sizeof(entry));
        memcpy(&entry, &proc, sizeof(entry));
        if (!entry) throw ScanError{L"TWAINの呼び出し口が見つかりません。"};
        // The Windows event-based 1.9 application protocol works with both DSM generations.
        app.ProtocolMajor = 1;
        app.ProtocolMinor = 9;
        app.Version.MajorNum = 1;
        app.Version.Language = TWLG_JAPANESE;
        app.Version.Country = TWCY_JAPAN;
        app.SupportedGroups = DG_CONTROL | DG_IMAGE;
        strcpy_s(app.Manufacturer, "ITScan");
        strcpy_s(app.ProductFamily, "ITScan");
        strcpy_s(app.ProductName, sizeof(void*) == 8 ? "ITScan64" : "ITScan32");
        check(control(DAT_PARENT, MSG_OPENDSM, &owner), L"TWAINマネージャーの起動");
        state = 3;
    }

    std::vector<TW_IDENTITY> sources() {
        std::vector<TW_IDENTITY> result;
        TW_IDENTITY id{};
        auto rc = control(DAT_IDENTITY, MSG_GETFIRST, &id);
        while (rc == TWRC_SUCCESS) {
            result.push_back(id);
            rc = control(DAT_IDENTITY, MSG_GETNEXT, &id);
        }
        if (rc != TWRC_ENDOFLIST) check(rc, L"スキャナーの列挙");
        return result;
    }

    void prepare(const std::wstring& selection) {
        auto available = sources();
        if (available.empty()) throw ScanError{L"対応するTWAINスキャナーが見つかりません。"};
        source = available.front();
        if (!selection.empty()) {
            auto it = std::find_if(available.begin(), available.end(), [&](const auto& id) {
                return sourceName(id) == selection;
            });
            if (it == available.end()) throw ScanError{selection + L" が見つかりません。ソースを選び直してください。"};
            source = *it;
        } else {
            TW_IDENTITY preferred{};
            if (control(DAT_IDENTITY, MSG_GETDEFAULT, &preferred) == TWRC_SUCCESS) source = preferred;
        }
        check(control(DAT_IDENTITY, MSG_OPENDS, &source), L"スキャナーの起動");
        state = 4;
        if (!nativeTransferSelected()) {
            auto rc = setCapability(ICAP_XFERMECH, TWTY_UINT16, TWSX_NATIVE);
            if (rc != TWRC_CHECKSTATUS || !nativeTransferSelected()) check(rc, L"ネイティブ画像転送の設定");
        }
        setCapability(CAP_XFERCOUNT, TWTY_INT16, TWON_DONTCARE32); // A fixed-count driver may reject this.
    }

    void acquire(const bool& closing, const std::function<void(HGLOBAL)>& savePage) {
        ui = {TRUE, FALSE, owner};
        auto rc = control(DAT_USERINTERFACE, MSG_ENABLEDS, &ui);
        if (rc == TWRC_CANCEL) return;
        check(rc, L"スキャナー画面の表示");
        state = 5;
        while (!closing) {
            MSG msg{};
            const int result = GetMessageW(&msg, nullptr, 0, 0);
            if (result < 0) throw ScanError{L"Windowsメッセージを取得できません。"};
            if (!result) { PostQuitMessage(static_cast<int>(msg.wParam)); return; }
            TW_EVENT event{&msg, MSG_NULL};
            rc = control(DAT_EVENT, MSG_PROCESSEVENT, &event);
            if (rc != TWRC_DSEVENT && rc != TWRC_NOTDSEVENT) check(rc, L"スキャナーからの通知");
            // ENDXFER with no pending pages leaves the source enabled (state 5).
            // Keep pumping events for the next batch until the driver requests close.
            if (event.TWMessage == MSG_XFERREADY) {
                transfer(closing, savePage);
                continue;
            }
            if (event.TWMessage == MSG_CLOSEDSREQ || event.TWMessage == MSG_CLOSEDSOK) return;
            if (rc != TWRC_DSEVENT) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
};

void appendProblem(std::wstring& text, bool legacy, const ScanError& error) {
    if (!text.empty()) text += L"\n";
    text += managerName(legacy) + L"　" + error.message;
}
}

std::vector<Source> listSources(HWND owner, std::wstring& warning, const bool& closing) {
    std::vector<Source> result;
    for (bool legacy : managers) {
        if (closing) break;
        try {
            Session session(owner);
            session.open(legacy);
            for (const auto& id : session.sources()) result.push_back({sourceName(id), legacy});
        } catch (const ScanError& error) {
            appendProblem(warning, legacy, error);
        }
    }
#ifdef _WIN64
    try {
        if (!closing) bridge32(owner, {}, closing, {}, &result);
    } catch (const ScanError& error) {
        if (!warning.empty()) warning += L"\n";
        warning += L"32ビット　" + error.message;
    }
#endif
    return result;
}

void scan(HWND owner, const Source& selection, const bool& closing,
          const std::function<void(HGLOBAL)>& savePage) {
#ifdef _WIN64
    if (selection.bridge) return bridge32(owner, selection, closing, savePage);
#endif
    std::wstring errors;
    for (bool legacy : managers) {
        if (closing) break;
        if (!selection.name.empty() && selection.legacy != legacy) continue;
        Session session(owner);
        try {
            session.open(legacy);
            session.prepare(selection.name);
        } catch (const ScanError& error) {
            appendProblem(errors, legacy, error);
            if (closing) return;
            continue;
        }
        // Once the driver's UI has been requested, never retry a scan on another source.
        if (!closing) session.acquire(closing, savePage);
        return;
    }
#ifdef _WIN64
    if (!closing && selection.name.empty()) {
        try { return bridge32(owner, selection, closing, savePage); }
        catch (const ScanError& error) { errors += L"\n32ビット　" + error.message; }
    }
#endif
    if (!closing) throw ScanError{errors};
}
