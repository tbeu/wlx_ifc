#include <windows.h>

HINSTANCE g_hInst = nullptr;

// Defined in wlx_ifc.cpp — detaches any still-running preview thread so
// the static std::thread destructor does not call std::terminate.
extern void CleanupPreviewThread();

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        g_hInst = hModule;
        DisableThreadLibraryCalls(hModule);
        break;
    case DLL_PROCESS_DETACH:
        CleanupPreviewThread();
        g_hInst = nullptr;
        break;
    default:
        break;
    }
    return TRUE;
}
