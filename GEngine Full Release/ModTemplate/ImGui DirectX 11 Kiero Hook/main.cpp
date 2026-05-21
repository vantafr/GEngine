#include <Windows.h>
#include "render_hook.h"

DWORD WINAPI MainThread(LPVOID)
{
    RenderHook::Init();
    return TRUE;
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, MainThread, module, 0, nullptr);
        if (thread)
            CloseHandle(thread);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        RenderHook::Shutdown();
    }
    return TRUE;
}
