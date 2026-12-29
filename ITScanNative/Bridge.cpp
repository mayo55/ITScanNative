#include "Scan.h"
#include <algorithm>
#include <memory>
#include <exception>

namespace {
struct Close {
    void operator()(HANDLE h) const { CloseHandle(h); }
};
using Handle = std::unique_ptr<void, Close>;

// Both builds use the same fixed-width layout. Only one chunk is outstanding.
// The host retains the TWAIN DIB until the client acknowledges the final save.
enum class Kind : DWORD { List, Scan, Source, Pixels, Done, Error };
struct Packet {
    Kind kind;
    DWORD legacy, size, owner, parent;
    LONG cancel;
    wchar_t text[2048];
    BYTE data[1024 * 1024];
};
static_assert(sizeof(Packet) == 24 + 4096 + 1024 * 1024);

struct View {
    Packet* p;
    explicit View(HANDLE mapping) : p(static_cast<Packet*>(
        MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Packet)))) {
        if (!p) throw ScanError{L"32ビットブリッジの共有メモリを開けません。"};
    }
    ~View() { UnmapViewOfFile(p); }
};

#ifdef _WIN64
struct FreePage {
    void operator()(void* h) const { GlobalFree(h); }
};

Handle startHost(HANDLE mapping, HANDLE ready, HANDLE ack) {
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) throw ScanError{L"アプリケーションの場所を取得できません。"};
    auto exe = std::filesystem::path(path).parent_path() / L"x86" / L"ITScan32.exe";
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --bridge";
    HANDLE handles[] = {mapping, ready, ack};
    for (HANDLE h : handles) cmd += L" " + std::to_wstring(HandleToULong(h));

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes))
        throw ScanError{L"32ビットブリッジを初期化できません。"};
    PROCESS_INFORMATION pi{};
    BOOL ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                        handles, sizeof(handles), nullptr, nullptr) &&
              CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD code = GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) throw ScanError{exe.wstring() + L" を起動できません（" + std::to_wstring(code) + L"）。"};
    CloseHandle(pi.hThread);
    AllowSetForegroundWindow(pi.dwProcessId);
    return Handle(pi.hProcess);
}
}

void bridge32(HWND owner, const Source& selection, const bool& closing,
              const std::function<void(HGLOBAL)>& savePage, std::vector<Source>* sources) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Packet), nullptr));
    Handle ready(CreateEventW(&sa, FALSE, FALSE, nullptr)), ack(CreateEventW(&sa, FALSE, FALSE, nullptr));
    if (!mapping || !ready || !ack) throw ScanError{L"32ビットブリッジの通信を準備できません。"};
    View view(mapping.get());
    auto& p = *view.p;
    p.kind = sources ? Kind::List : Kind::Scan;
    p.owner = HandleToULong(owner);
    p.parent = GetCurrentProcessId();
    p.legacy = selection.legacy;
    if (selection.name.size() >= ARRAYSIZE(p.text)) throw ScanError{L"ソース名が長すぎます。"};
    wcscpy_s(p.text, selection.name.c_str());
    auto child = startHost(mapping.get(), ready.get(), ack.get());
    HANDLE waits[] = {ready.get(), child.get()};
    std::unique_ptr<void, FreePage> page;
    DWORD offset = 0, pageSize = 0;
    bool done = false, quitting = false;
    int quitCode = 0;
    std::exception_ptr failure;
    for (;;) {
        if (closing || quitting || failure) InterlockedExchange(&p.cancel, 1);
        DWORD rc = MsgWaitForMultipleObjectsEx(2, waits, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (rc == WAIT_OBJECT_0 + 1) break;
        if (rc == WAIT_OBJECT_0 + 2) {
            MSG msg{};
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { quitting = true; quitCode = static_cast<int>(msg.wParam); }
                else { TranslateMessage(&msg); DispatchMessageW(&msg); }
            }
            continue;
        }
        if (rc != WAIT_OBJECT_0) {
            InterlockedExchange(&p.cancel, 1);
            SetEvent(ack.get());
            throw ScanError{L"32ビットブリッジの応答を取得できません。"};
        }
        try {
            if (!p.cancel) {
                p.text[ARRAYSIZE(p.text) - 1] = 0;
                if (p.kind == Kind::Source && sources) {
                    sources->push_back({p.text, p.legacy != 0, true});
                } else if (p.kind == Kind::Pixels && !sources && p.size > offset) {
                    if (!offset) {
                        pageSize = p.size;
                        page.reset(GlobalAlloc(GMEM_MOVEABLE, pageSize));
                    }
                    if (p.size != pageSize || pageSize <= offset)
                        throw ScanError{L"転送中に画像サイズが変わりました。"};
                    auto dst = static_cast<BYTE*>(GlobalLock(page.get()));
                    if (!dst) throw ScanError{L"受信画像用メモリを確保できません。"};
                    DWORD count = std::min<DWORD>(pageSize - offset, sizeof(p.data));
                    memcpy(dst + offset, p.data, count);
                    GlobalUnlock(page.get());
                    offset += count;
                    if (offset == pageSize) {
                        savePage(page.get());
                        page.reset();
                        offset = 0;
                    }
                } else if (p.kind == Kind::Error) throw ScanError{p.text};
                else if (p.kind == Kind::Done && !offset) done = true;
                else throw ScanError{L"32ビットブリッジの応答が不正です。"};
            }
        } catch (...) {
            failure = std::current_exception();
            InterlockedExchange(&p.cancel, 1);
        }
        SetEvent(ack.get());
    }
    if (quitting) PostQuitMessage(quitCode);
    if (failure) std::rethrow_exception(failure);
    DWORD code = 0;
    if (!closing && !quitting && (!done || !GetExitCodeProcess(child.get(), &code) || code))
        throw ScanError{L"32ビットブリッジが予期せず終了しました。"};
}
#else
struct Host {
    Packet& p;
    HANDLE ready, ack, parent;
    bool closing = false;

    bool cancelled() {
        closing = p.cancel || WaitForSingleObject(parent, 0) != WAIT_TIMEOUT;
        return closing;
    }

    void send(Kind kind, const std::wstring& text = {}) {
        p.kind = kind;
        wcsncpy_s(p.text, text.c_str(), _TRUNCATE);
        HANDLE waits[] = {ack, parent};
        if (cancelled() || !SetEvent(ready) ||
            WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 || cancelled())
            throw ScanError{L"ブリッジの通信が終了しました。"};
    }

    void transfer(HGLOBAL dib) {
        const DWORD size = GlobalSize(dib);
        if (!size) throw ScanError{L"転送画像のサイズが不正です。"};
        p.size = size;
        auto bytes = static_cast<const BYTE*>(GlobalLock(dib));
        if (!bytes) throw ScanError{L"転送画像を開けません。"};
        try {
            for (DWORD offset = 0; offset < size;) {
                DWORD count = std::min<DWORD>(size - offset, sizeof(p.data));
                memcpy(p.data, bytes + offset, count);
                send(Kind::Pixels);
                offset += count;
            }
        } catch (...) { GlobalUnlock(dib); throw; }
        GlobalUnlock(dib);
    }
};

void CALLBACK pollParent(HWND hwnd, UINT, UINT_PTR, DWORD) {
    auto host = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (host) host->cancelled();
}
}

int runHost(const wchar_t* args) {
    DWORD m, r, a;
    if (swscanf_s(args, L"%lu %lu %lu", &m, &r, &a) != 3) return 1;
    try {
        Handle mapping(ULongToHandle(m)), ready(ULongToHandle(r)), ack(ULongToHandle(a));
        View view(mapping.get());
        auto& p = *view.p;
        Handle parent(OpenProcess(SYNCHRONIZE, FALSE, p.parent));
        if (!parent) return 1;
        Host host{p, ready.get(), ack.get(), parent.get()};
        // TWAIN events must be delivered on this process's message queue.
        HWND window = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"ITScan32", WS_POPUP,
            0, 0, 0, 0, static_cast<HWND>(ULongToHandle(p.owner)), nullptr, GetModuleHandleW(nullptr), nullptr);
        std::wstring error;
        try {
            if (!window || !SetTimer(window, 1, 200, pollParent))
                throw ScanError{L"32ビットTWAIN用のウィンドウを作成できません。"};
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&host));
            if (p.kind == Kind::List) {
                for (const auto& item : listSources(window, error, host.closing)) {
                    p.legacy = item.legacy;
                    host.send(Kind::Source, item.name);
                }
            } else if (p.kind == Kind::Scan) {
                scan(window, {p.text, p.legacy != 0}, host.closing,
                     [&](HGLOBAL dib) { host.transfer(dib); });
            } else throw ScanError{L"ブリッジの要求が不正です。"};
        } catch (const ScanError& e) { error = e.message; }
        catch (...) { error = L"32ビットブリッジのリソースが不足しています。"; }
        if (window) DestroyWindow(window);
        if (!host.cancelled()) host.send(error.empty() ? Kind::Done : Kind::Error, error);
        return 0;
    } catch (...) { return 1; }
}
#endif
