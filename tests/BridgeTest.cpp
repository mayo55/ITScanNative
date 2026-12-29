#include "Scan.h"
#include <cassert>
#include <algorithm>
#include <cstdio>
#include <fstream>

static void checkSession() {
    std::ifstream log("session.log");
    std::string events;
    log >> events;
    // One manager, source and enabled UI across both batches, then ordered teardown.
    assert(events == "MSEBPPBPCDsm");
}

int main(int argc, char**) {
    HWND owner = CreateWindowW(L"STATIC", L"Test", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    assert(owner);
    bool closing = false;
    bool direct = argc > 1;
    std::wstring warning;
    auto sources = listSources(owner, warning, closing);
    auto test = std::find_if(sources.begin(), sources.end(), [direct](const Source& s) {
        return s.bridge == !direct && !s.legacy && s.name == L"BridgeTest";
    });
    assert(test != sources.end());
    int pages = 0;
    auto receive = [&](HGLOBAL dib) {
        ++pages;
        assert(GlobalSize(dib) >= 3145728 + sizeof(BITMAPINFOHEADER));
        auto pixels = static_cast<BYTE*>(GlobalLock(dib)) + sizeof(BITMAPINFOHEADER);
        assert(std::all_of(pixels, pixels + 3145728, [&](BYTE b) { return b == pages; }));
        GlobalUnlock(dib);
    };
    std::remove("session.log");
    scan(owner, *test, closing, receive);
    assert(pages == 3);
    checkSession();
    if (direct) {
        DestroyWindow(owner);
        printf("PASS: %zu-bit native session, two batches, ordered close\n", sizeof(void*) * 8);
        return 0;
    }
    std::remove("session.log");
    pages = 0;
    scan(owner, {}, closing, receive); // No x64 DSM in this directory.
    assert(pages == 3);
    checkSession();
    SetEnvironmentVariableW(L"ITSCAN_TEST_CANCEL", L"1");
    scan(owner, {}, closing, receive);
    assert(pages == 3);
    SetEnvironmentVariableW(L"ITSCAN_TEST_CANCEL", nullptr);
    pages = 0;
    try {
        scan(owner, *test, closing, [&](HGLOBAL) { ++pages; throw ScanError{L"save failed"}; });
        assert(false);
    } catch (const ScanError& e) { assert(e.message == L"save failed" && pages == 1); }
    DestroyWindow(owner);
    puts("PASS: enumeration, explicit, fallback, repeated batches, ordered close, multi-page chunks, cancellation, save failure");
}
