// Stand-alone test exe that loads an IFC file with spdlog logging enabled.
// Usage: test_ifc.exe <path-to-ifc-or-ifczip>

#include <windows.h>
#include <cstdio>

// Import ListLoadW from the plugin DLL
typedef HWND(__stdcall* ListLoadW_t)(HWND, WCHAR*, int);
typedef void(__stdcall* ListCloseWindow_t)(HWND);

int wmain(int argc, wchar_t* argv[])
{
    if (argc < 2)
    {
        wprintf(L"Usage: test_ifc.exe <ifc-file>\n");
        return 1;
    }

    // Load the plugin DLL
    HMODULE hDll = LoadLibraryW(L"ifcViewer.wlx64");
    if (!hDll)
        hDll = LoadLibraryW(L"ifcViewer.wlx");
    if (!hDll)
    {
        wprintf(L"ERROR: Could not load ifcViewer.wlx64 or ifcViewer.wlx\n");
        return 1;
    }

    auto pListLoadW = (ListLoadW_t)GetProcAddress(hDll, "ListLoadW");
    auto pListCloseWindow = (ListCloseWindow_t)GetProcAddress(hDll, "ListCloseWindow");
    if (!pListLoadW)
    {
        wprintf(L"ERROR: ListLoadW not found in DLL\n");
        FreeLibrary(hDll);
        return 1;
    }

    wprintf(L"Loading: %s\n", argv[1]);

    // Create a hidden top-level window as parent
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TestIFCParent";
    RegisterClassW(&wc);

    HWND hParent = CreateWindowExW(0, L"TestIFCParent", L"TestIFC",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 800, 600,
        nullptr, nullptr, wc.hInstance, nullptr);

    HWND hPlugin = pListLoadW(hParent, argv[1], 0);

    if (hPlugin)
    {
        wprintf(L"OK: ListLoadW succeeded (HWND=%p)\n", (void*)hPlugin);
        if (pListCloseWindow)
            pListCloseWindow(hPlugin);
    }
    else
    {
        wprintf(L"FAIL: ListLoadW returned NULL\n");
    }

    DestroyWindow(hParent);
    FreeLibrary(hDll);
    return hPlugin ? 0 : 2;
}
