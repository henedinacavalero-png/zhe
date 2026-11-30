// ------------------------------------------------------------------
// enum_cam.cpp - list DirectShow video input devices in the current
//                process bitness (x64 build = 64-bit registry view,
//                x86 build = WOW6432Node / 32-bit registry view).
//
// Build (both architectures) is handled by scripts\build_softcam.bat
// Output lines are UTF-8:
//     ARCH: x64|x86
//     DEVICE: <friendly name>
//     COUNT: <n>
// Exit code 0 always (device presence is judged from output).
// ------------------------------------------------------------------
#include <windows.h>
#include <dshow.h>
#include <stdio.h>

static void PrintUtf8(const wchar_t* w)
{
    if (!w) return;
    char buf[1024];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), NULL, NULL);
    if (n > 0) printf("%s", buf);
}

int main()
{
    SetConsoleOutputCP(CP_UTF8);

    printf("ARCH: %s\n", sizeof(void*) == 8 ? "x64" : "x86");

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    {
        printf("ERROR: CoInitializeEx 0x%08lX\n", (unsigned long)hr);
        return 0;
    }

    ICreateDevEnum* pDevEnum = NULL;
    hr = CoCreateInstance(CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER,
                          IID_ICreateDevEnum, (void**)&pDevEnum);
    if (FAILED(hr) || !pDevEnum)
    {
        printf("ERROR: CoCreateInstance(SystemDeviceEnum) 0x%08lX\n", (unsigned long)hr);
        return 0;
    }

    IEnumMoniker* pEnum = NULL;
    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    if (hr != S_OK || !pEnum)
    {
        // S_FALSE simply means "category exists but is empty"
        printf("COUNT: 0\n");
        pDevEnum->Release();
        return 0;
    }

    int count = 0;
    IMoniker* pMoniker = NULL;
    while (pEnum->Next(1, &pMoniker, NULL) == S_OK)
    {
        IPropertyBag* pBag = NULL;
        hr = pMoniker->BindToStorage(NULL, NULL, IID_IPropertyBag, (void**)&pBag);
        if (SUCCEEDED(hr) && pBag)
        {
            VARIANT var;
            VariantInit(&var);
            hr = pBag->Read(L"FriendlyName", &var, NULL);
            if (SUCCEEDED(hr))
            {
                printf("DEVICE: ");
                PrintUtf8(var.bstrVal);
                printf("\n");
                VariantClear(&var);
                count++;
            }
            pBag->Release();
        }
        pMoniker->Release();
        pMoniker = NULL;
    }

    printf("COUNT: %d\n", count);

    pEnum->Release();
    pDevEnum->Release();
    return 0;
}