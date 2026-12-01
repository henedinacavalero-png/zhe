// ------------------------------------------------------------------
// show_cam_props.cpp - open the native DirectShow property sheet of a
// camera (the same dialog Device Manager / Devices and Printers shows),
// so the property set can be compared against --dump-cam-props.
//
// usage: show_cam_props.exe ["substring of device name"]
// ------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <dshow.h>
#include <olectl.h>
#include <stdio.h>
#include <string>

static std::wstring ArgToWide(const char* s) {
    if (!s || !s[0]) return {};
    int len = (int)strlen(s);
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(CP_ACP, 0, s, len, nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s, len, w.data(), n);
    return w;
}

int main(int argc, char** argv) {
    const std::wstring wanted = (argc > 1) ? ArgToWide(argv[1]) : L"";
    wchar_t filterName[256] = L"Camera Properties";

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    OleInitialize(nullptr);

    ICreateDevEnum* devEnum = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_ICreateDevEnum, (void**)&devEnum);
    if (FAILED(hr)) {
        printf("SystemDeviceEnum failed 0x%08lX\n", (unsigned long)hr);
        return 1;
    }

    IEnumMoniker* en = nullptr;
    if (FAILED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &en, 0)) || !en) {
        printf("no camera category\n");
        return 1;
    }

    IMoniker* target = nullptr;
    IMoniker* mon = nullptr;
    while (en->Next(1, &mon, nullptr) == S_OK) {
        IPropertyBag* bag = nullptr;
        if (SUCCEEDED(mon->BindToStorage(nullptr, nullptr, IID_IPropertyBag, (void**)&bag)) && bag) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr)) && v.bstrVal) {
                printf("device: %ls\n", v.bstrVal);
                if (wanted.empty() || wcsstr(v.bstrVal, wanted.c_str())) {
                    target = mon;
                    wcsncpy_s(filterName, v.bstrVal, _TRUNCATE);
                    VariantClear(&v);
                    bag->Release();
                    break;
                }
                VariantClear(&v);
            }
            bag->Release();
        }
        mon->Release();
        mon = nullptr;
    }
    en->Release();
    devEnum->Release();

    if (!target) {
        printf("camera not found\n");
        return 2;
    }

    IBaseFilter* filter = nullptr;
    hr = target->BindToObject(nullptr, nullptr, IID_IBaseFilter, (void**)&filter);
    target->Release();
    if (FAILED(hr) || !filter) {
        printf("BindToObject failed 0x%08lX\n", (unsigned long)hr);
        return 3;
    }

    ISpecifyPropertyPages* pages = nullptr;
    hr = filter->QueryInterface(IID_ISpecifyPropertyPages, (void**)&pages);
    if (FAILED(hr) || !pages) {
        printf("ISpecifyPropertyPages unavailable 0x%08lX\n", (unsigned long)hr);
        return 4;
    }

    CAUUID ca = {};
    hr = pages->GetPages(&ca);
    if (FAILED(hr)) {
        printf("GetPages failed 0x%08lX\n", (unsigned long)hr);
        return 5;
    }
    printf("property pages: %lu\n", (unsigned long)ca.cElems);
    fflush(stdout);

    OleCreatePropertyFrame(nullptr, 80, 80, filterName, 1, (LPUNKNOWN*)&filter, ca.cElems, ca.pElems,
                           0, 0, nullptr);

    CoTaskMemFree(ca.pElems);
    pages->Release();
    filter->Release();
    OleUninitialize();
    CoUninitialize();
    return 0;
}