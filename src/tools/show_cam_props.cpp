// ------------------------------------------------------------------
// show_cam_props.cpp - open the native DirectShow property sheet of a
// camera (the same dialog Device Manager / Devices and Printers shows).
//
// Uses wmain (native UTF-16) so Chinese device names such as
// "罗技高清网络摄像机 C930c" and Unicode install paths match cleanly.
//
// usage: show_cam_props.exe ["device name or substring"]
// ------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <dshow.h>
#include <olectl.h>
#include <stdio.h>
#include <cwchar>
#include <string>
#include <vector>

static bool IsSoftcamName(const std::wstring& s) {
    return s.find(L"DirectShow Softcam") != std::wstring::npos;
}

int wmain(int argc, wchar_t** argv) {
    const std::wstring wanted = (argc > 1 && argv[1]) ? std::wstring(argv[1]) : L"";
    wchar_t filterName[256] = L"Camera Properties";

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    OleInitialize(nullptr);

    ICreateDevEnum* devEnum = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_ICreateDevEnum, (void**)&devEnum);
    if (FAILED(hr) || !devEnum) {
        OleUninitialize();
        CoUninitialize();
        return 1;
    }

    IEnumMoniker* en = nullptr;
    if (FAILED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &en, 0)) || !en) {
        devEnum->Release();
        OleUninitialize();
        CoUninitialize();
        return 1;
    }

    struct DevEntry {
        IMoniker* mon = nullptr;
        std::wstring name;
    };
    std::vector<DevEntry> devs;
    IMoniker* mon = nullptr;
    while (en->Next(1, &mon, nullptr) == S_OK && mon) {
        std::wstring name;
        IPropertyBag* bag = nullptr;
        if (SUCCEEDED(mon->BindToStorage(nullptr, nullptr, IID_IPropertyBag, (void**)&bag)) && bag) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr)) && v.bstrVal) {
                name = v.bstrVal;
            }
            VariantClear(&v);
            bag->Release();
        }
        devs.push_back({mon, name});
        mon = nullptr;
    }
    en->Release();
    devEnum->Release();

    IMoniker* target = nullptr;
    // Pass 1: exact case-insensitive match
    if (!wanted.empty()) {
        for (const auto& d : devs) {
            if (_wcsicmp(d.name.c_str(), wanted.c_str()) == 0) {
                target = d.mon;
                wcsncpy_s(filterName, d.name.c_str(), _TRUNCATE);
                break;
            }
        }
    }
    // Pass 2: bidirectional substring match (handles driver prefix/suffix quirks)
    if (!target && !wanted.empty()) {
        for (const auto& d : devs) {
            if (!d.name.empty() &&
                (d.name.find(wanted) != std::wstring::npos ||
                 wanted.find(d.name) != std::wstring::npos)) {
                target = d.mon;
                wcsncpy_s(filterName, d.name.c_str(), _TRUNCATE);
                break;
            }
        }
    }
    // Pass 3: fallback to first non-Softcam camera when wanted was empty
    if (!target && wanted.empty()) {
        for (const auto& d : devs) {
            if (!IsSoftcamName(d.name)) {
                target = d.mon;
                wcsncpy_s(filterName, d.name.c_str(), _TRUNCATE);
                break;
            }
        }
    }

    if (target) target->AddRef();
    for (auto& d : devs) {
        if (d.mon) d.mon->Release();
    }

    if (!target) {
        OleUninitialize();
        CoUninitialize();
        return 2;
    }

    IBaseFilter* filter = nullptr;
    hr = target->BindToObject(nullptr, nullptr, IID_IBaseFilter, (void**)&filter);
    target->Release();
    if (FAILED(hr) || !filter) {
        OleUninitialize();
        CoUninitialize();
        return 3;
    }

    ISpecifyPropertyPages* pages = nullptr;
    hr = filter->QueryInterface(IID_ISpecifyPropertyPages, (void**)&pages);
    if (FAILED(hr) || !pages) {
        filter->Release();
        OleUninitialize();
        CoUninitialize();
        return 4;
    }

    CAUUID ca = {};
    hr = pages->GetPages(&ca);
    if (FAILED(hr) || ca.cElems == 0) {
        if (ca.pElems) CoTaskMemFree(ca.pElems);
        pages->Release();
        filter->Release();
        OleUninitialize();
        CoUninitialize();
        return 5;
    }

    // Create a hidden foreground owner window so the property sheet pops cleanly to the front.
    HWND owner = CreateWindowExW(WS_EX_TOPMOST, L"STATIC", L"", WS_POPUP,
                                 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (owner) SetForegroundWindow(owner);

    OleCreatePropertyFrame(owner, 80, 80, filterName, 1, (LPUNKNOWN*)&filter, ca.cElems, ca.pElems,
                           0, 0, nullptr);

    if (owner) DestroyWindow(owner);
    CoTaskMemFree(ca.pElems);
    pages->Release();
    filter->Release();
    OleUninitialize();
    CoUninitialize();
    return 0;
}
