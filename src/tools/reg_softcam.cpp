// ------------------------------------------------------------------
// reg_softcam.cpp - headless registration helper for DirectShow Softcam.
//
// Calls exactly the same DLL exports that the official
// examples\softcam_installer\softcam_installer.exe calls
// (DllRegisterServer / DllUnregisterServer), but without the modal
// MessageBox, so it can be driven from batch scripts and install.bat.
//
// Usage:
//   reg_softcam.exe register   <softcam.dll>
//   reg_softcam.exe unregister <softcam.dll>
//
// Exit codes: 0 ok, 2 bad args, 3 LoadLibrary failed,
//             4 export missing, 5 DllRegisterServer returned failure
// ------------------------------------------------------------------
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (STDAPICALLTYPE *PFN_DLLSERVER)(void);

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        printf("usage: reg_softcam.exe register|unregister <softcam.dll path>\n");
        return 2;
    }

    int doRegister = (_stricmp(argv[1], "register") == 0) ? 1 : 0;
    int doUnregister = (_stricmp(argv[1], "unregister") == 0) ? 1 : 0;
    if (!doRegister && !doUnregister)
    {
        printf("ERROR: invalid action '%s'\n", argv[1]);
        return 2;
    }

    const char* dllPath = argv[2];
    printf("dll   : %s\n", dllPath);
    printf("action: %s\n", doRegister ? "register" : "unregister");

    HMODULE hmod = LoadLibraryA(dllPath);
    if (!hmod)
    {
        printf("ERROR: LoadLibraryA failed, GetLastError=%lu\n", GetLastError());
        return 3;
    }

    const char* entry = doRegister ? "DllRegisterServer" : "DllUnregisterServer";
    PFN_DLLSERVER pfn = (PFN_DLLSERVER)GetProcAddress(hmod, entry);
    if (!pfn)
    {
        printf("ERROR: export %s not found in DLL\n", entry);
        FreeLibrary(hmod);
        return 4;
    }

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    HRESULT hr = pfn();
    printf("%s -> hr=0x%08lX\n", entry, (unsigned long)hr);

    FreeLibrary(hmod);
    CoUninitialize();

    if (SUCCEEDED(hr))
    {
        printf("RESULT: OK\n");
        return 0;
    }
    printf("RESULT: FAILED\n");
    return 5;
}