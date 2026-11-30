// ------------------------------------------------------------------
// set_cam_prop.cpp - one-shot hardware property writer for A/B testing
//   usage: set_cam_prop.exe zoom 400
//          set_cam_prop.exe brightness -20
// ------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <dshow.h>
#include <ks.h>
#include <ksmedia.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const GUID kSetCam = {0xC6E13370, 0x30AC, 0x11d0, {0xa1, 0x8c, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};
static const GUID kIIDKs = {0x28F54685, 0x06FD, 0x11D2, {0xB2, 0x7A, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}};
struct IKsX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE KsProperty(PKSPROPERTY p, ULONG pl, PVOID pd, ULONG dl, PULONG br) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsMethod(PKSMETHOD m, ULONG ml, PVOID md, ULONG dl, PULONG br) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsEvent(PKSEVENT e, ULONG el, PVOID ed, ULONG dl, PULONG br) = 0;
};

int main(int argc, char** argv) {
    if (argc < 3) {
        printf("usage: set_cam_prop.exe <prop> <value>\n");
        return 1;
    }
    const char* name = argv[1];
    const long value = atol(argv[2]);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 1);
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    MFEnumDeviceSources(attrs, &devices, &count);
    attrs->Release();
    if (count == 0) return 2;

    IMFMediaSource* source = nullptr;
    HRESULT hr = devices[0]->ActivateObject(IID_PPV_ARGS(&source));
    for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
    CoTaskMemFree(devices);
    if (FAILED(hr)) return 3;

    IAMCameraControl* cam = nullptr;
    IAMVideoProcAmp* proc = nullptr;
    source->QueryInterface(IID_PPV_ARGS(&cam));
    source->QueryInterface(IID_PPV_ARGS(&proc));

    int id = -1;
    bool isCam = false;
    if (strcmp(name, "zoom") == 0) { id = CameraControl_Zoom; isCam = true; }
    else if (strcmp(name, "pan") == 0) { id = CameraControl_Pan; isCam = true; }
    else if (strcmp(name, "tilt") == 0) { id = CameraControl_Tilt; isCam = true; }
    else if (strcmp(name, "roll") == 0) { id = CameraControl_Roll; isCam = true; }
    else if (strcmp(name, "exposure") == 0) { id = CameraControl_Exposure; isCam = true; }
    else if (strcmp(name, "brightness") == 0) { id = VideoProcAmp_Brightness; }
    else if (strcmp(name, "contrast") == 0) { id = VideoProcAmp_Contrast; }

    if (strcmp(name, "lowlight") == 0) {
        IKsX* ks = nullptr;
        if (SUCCEEDED(source->QueryInterface(kIIDKs, (void**)&ks)) && ks) {
            KSPROPERTY_CAMERACONTROL_S d = {};
            d.Property.Set = kSetCam;
            d.Property.Id = KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY;
            d.Property.Flags = KSPROPERTY_TYPE_SET;
            d.Value = value;
            ULONG ret = 0;
            HRESULT hk = ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &ret);
            printf("KS lowlight set=%ld -> hr=0x%08lX\n", value, (unsigned long)hk);
            ks->Release();
            if (cam) cam->Release();
            if (proc) proc->Release();
            source->Release();
            MFShutdown();
            CoUninitialize();
            return 0;
        }
    }

    if (id < 0) { printf("unknown prop %s\n", name); return 4; }

    if (argc > 3 && strcmp(argv[3], "--ks") == 0 && isCam) {
        IKsX* ks = nullptr;
        if (SUCCEEDED(source->QueryInterface(kIIDKs, (void**)&ks)) && ks) {
            KSPROPERTY_CAMERACONTROL_S d = {};
            d.Property.Set = kSetCam;
            d.Property.Id = id;
            d.Property.Flags = KSPROPERTY_TYPE_SET;
            d.Value = value;
            d.Flags = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
            ULONG ret = 0;
            HRESULT hk = ks->KsProperty(&d.Property, sizeof(d), &d, sizeof(d), &ret);
            KSPROPERTY_CAMERACONTROL_S g = {};
            g.Property.Set = kSetCam;
            g.Property.Id = id;
            g.Property.Flags = KSPROPERTY_TYPE_GET;
            ULONG ret2 = 0;
            ks->KsProperty(&g.Property, sizeof(g), &g, sizeof(g), &ret2);
            printf("KS %s set=%ld -> hr=0x%08lX readback=%ld\n", name, value, (unsigned long)hk, g.Value);
            ks->Release();
            if (cam) cam->Release();
            if (proc) proc->Release();
            source->Release();
            MFShutdown();
            CoUninitialize();
            return 0;
        }
    }

    const bool wantAuto = (argc > 3 && strcmp(argv[3], "--auto") == 0);
    hr = isCam ? cam->Set(id, value, wantAuto ? CameraControl_Flags_Auto : CameraControl_Flags_Manual)
               : proc->Set(id, value, wantAuto ? VideoProcAmp_Flags_Auto : VideoProcAmp_Flags_Manual);
    long rb = 0, flags = 0;
    HRESULT h2 = isCam ? cam->Get(id, &rb, &flags) : proc->Get(id, &rb, &flags);
    printf("%s set=%ld -> hr=0x%08lX readback=%ld (get hr=0x%08lX)\n", name, value,
           (unsigned long)hr, rb, (unsigned long)h2);

    if (cam) cam->Release();
    if (proc) proc->Release();
    source->Release();
    MFShutdown();
    CoUninitialize();
    return 0;
}