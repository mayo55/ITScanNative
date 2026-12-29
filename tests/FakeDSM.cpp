#include <windows.h>
#include "include/twain.h"
#include <cstring>
#include <cstdio>

// Only installed in the isolated test output directory.
#ifdef _WIN64
#pragma comment(linker, "/EXPORT:DSM_Entry=FakeEntry")
#else
#pragma comment(linker, "/EXPORT:DSM_Entry=_FakeEntry@24")
#endif

static void trace(char marker) {
    FILE* log = nullptr;
    if (fopen_s(&log, "session.log", "ab") == 0) {
        fputc(marker, log);
        fclose(log);
    }
}

extern "C" TW_UINT16 WINAPI FakeEntry(TW_IDENTITY*, TW_IDENTITY*, TW_UINT32, TW_UINT16 type,
                                       TW_UINT16 msg, void* data) {
    static int page;
    static HWND owner;
    constexpr UINT notify = WM_APP + 91;
    if (type == DAT_PARENT && msg == MSG_OPENDSM) trace('M');
    if (type == DAT_IDENTITY && msg == MSG_OPENDS) trace('S');
    if (type == DAT_USERINTERFACE && msg == MSG_DISABLEDS) trace('D');
    if (type == DAT_IDENTITY && msg == MSG_CLOSEDS) trace('s');
    if (type == DAT_PARENT && msg == MSG_CLOSEDSM) trace('m');
    if (type == DAT_IDENTITY) {
        if (msg == MSG_GETNEXT) return TWRC_ENDOFLIST;
        if (msg == MSG_GETFIRST || msg == MSG_GETDEFAULT)
            strcpy_s(static_cast<TW_IDENTITY*>(data)->ProductName, "BridgeTest");
    }
    if (type == DAT_USERINTERFACE && msg == MSG_ENABLEDS) {
        if (GetEnvironmentVariableW(L"ITSCAN_TEST_CANCEL", nullptr, 0)) return TWRC_CANCEL;
        trace('E');
        owner = static_cast<HWND>(static_cast<TW_USERINTERFACE*>(data)->hParent);
        PostMessageW(owner, notify, MSG_XFERREADY, 0);
    }
    if (type == DAT_EVENT) {
        auto event = static_cast<TW_EVENT*>(data);
        auto message = static_cast<MSG*>(event->pEvent);
        if (message->message != notify) return TWRC_NOTDSEVENT;
        event->TWMessage = static_cast<TW_UINT16>(message->wParam);
        trace(event->TWMessage == MSG_XFERREADY ? 'B' : 'C');
        return TWRC_DSEVENT;
    }
    if (type == DAT_IMAGENATIVEXFER) {
        trace('P');
        HGLOBAL block = GlobalAlloc(GHND, sizeof(BITMAPINFOHEADER) + 1024 * 1024 * 3);
        auto info = static_cast<BITMAPINFOHEADER*>(GlobalLock(block));
        info->biSize = sizeof(*info);
        info->biWidth = info->biHeight = 1024;
        info->biBitCount = 24;
        info->biPlanes = 1;
        memset(info + 1, ++page, 1024 * 1024 * 3);
        GlobalUnlock(block);
        *static_cast<HGLOBAL*>(data) = block;
        return TWRC_XFERDONE;
    }
    if (type == DAT_PENDINGXFERS && msg == MSG_ENDXFER) {
        // Two pages from the first press, one from the second, then Close.
        static_cast<TW_PENDINGXFERS*>(data)->Count = page == 1 ? 1 : 0;
        if (page == 2) PostMessageW(owner, notify, MSG_XFERREADY, 0);
        if (page == 3) PostMessageW(owner, notify,
            sizeof(void*) == 8 ? MSG_CLOSEDSOK : MSG_CLOSEDSREQ, 0);
    }
    return TWRC_SUCCESS;
}
