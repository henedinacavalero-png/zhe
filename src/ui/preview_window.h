// ------------------------------------------------------------------
// preview_window.h - Win32 + DirectX11 + ImGui control panel
//
// A separate GL-free window on purpose: GPUPixel creates its own hidden
// OpenGL context internally, so our UI must not touch GL.
// ------------------------------------------------------------------
#pragma once

#ifndef NOMINMAX
#define NOMINMAX  // keep std::min / std::max usable next to windows.h
#endif

#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "beauty/animated_fx_filter.h"
#include "beauty/beauty_engine.h"
#include "beauty/chroma_key_filter.h"
#include "beauty/cube_lut.h"
#include "beauty/overlay_filter.h"
#include "capture/camera_props.h"
#include "config.h"
#include "presets.h"
#include "ui/ui_theme.h"

struct UiState {
    BeautyParams params;
    std::vector<std::string> devices;
    int deviceIndex = -1;
    bool cameraAdded = false;       // true only after user explicitly adds a camera to this scene
    bool deviceChanged = false;     // user picked/added a camera
    bool cameraRemoveRequested = false;  // user clicked x to detach camera from current scene
    bool deviceRefreshRequested = false; // user clicked refresh inside camera picker
    bool saveRequested = false;   // "保存为默认配置"
    bool nativePropsRequested = false;  // "画面调整…" -> open the driver property sheet
    bool fluentMode = false;         // Persisted manual preference only.
    bool autoFluentActive = false;   // Session only; Pump clears it on manual return to standard.
    bool portraitOutput = false;  // Global final-output 90° CCW rotation, independent of scene crop.
    bool pushEnabled = true;
    bool pushConnected = false;
    unsigned long long sentFrames = 0;
    std::string status;
    CameraProps* props = nullptr;   // hardware controls of the live camera (may be null)

    // --- redesigned 4-zone workbench state ---
    // 0=collapsed, 1=美颜, 2=美妆, 3=滤镜, 4=抠图, 5=贴纸, 6=特效, 7=画面, 8=设置
    int drawer = 0;
    int beautySubTab = 0;    // 0 = 美肤, 1 = 五官整形
    int sculptTab = 0;       // 0=比例 1=脸型 2=眼睛 3=鼻子 4=嘴巴 5=眉毛 6=其他
    int colorSubTab = 0;     // 0 = 风格与 LUT, 1 = 专业调色
    int exprSubTab = 0;      // 面部贴纸
    int fxSubTab = 0;        // 0 = 抖音特效, 1 = 氛围粒子
    int frameSubTab = 0;     // 画面构图
    int faceTrackState = 0;  // 0=未加载 1=加载中 2=就绪(已检测到人脸) 3=就绪(未检测到) 4=失败
    int segState = 0;        // 0=未加载 1=加载中 2=已就绪 3=失败 (AI 前景抠图)
    bool hasRvmModel = false;    // models/rvm_mobilenetv3_fp32.onnx available on disk
    float segAvgMs = 0.0f;       // smoothed AI matting inference ms
    int aiMatteQuality = 0;      // 0=自动 1=高清(448x252) 2=均衡(320x180) 3=极速(256x144)
    int segActiveTier = 1;       // live active MatteEngine: 0=Fast, 1=RvmHd, 2=RvmBalanced
    bool chromaProtectActive = false;     // A valid person mask is actually applied to the key.
    bool chromaProtectThrottled = false;  // Auto load reduction slows mask refresh.
    ExpressionLiveState liveExpr;
    std::vector<StickerEntry> stickers;
    bool stickerRefreshRequested = false;
    bool stickerImportRequested = false;
    bool stickerResetRequested = false;  // Restore recommended placement for the current sticker.
    bool popupOpen = false;
    bool popupToggleRequested = false;
    bool showHotkeysModal = false;
    bool snapshotPngRequested = false;
    std::string toastText;
    double toastUntilMs = 0.0;
    bool showGrid = false;   // preview-only rule-of-thirds overlay (never sent to Softcam)
    bool splitCompare = false;   // preview-only draggable split-screen before/after
    float splitRatio = 0.5f;     // 0.05..0.95 split divider position

    // Free-crop interaction (v5.5). Blue selection box + corner handles live
    // only in the preview layer, never in the Softcam stream.
    bool cropMode = false;       // true while the crop handles are active
    int  cropDrag = 0;           // 0=none 1=move canvas 2..5 = corner 6..9 = crop edge
    bool chromaPicking = false;          // canvas eyedropper mode active
    bool chromaPickCommit = false;       // Sample the preview at (chromaPickU, chromaPickV).
    // Final output UV, origin at top left. Main undoes portrait, 4:3 and the displayed transform.
    float chromaPickU = 0.5f;
    float chromaPickV = 0.5f;
    bool chromaAutoSampleRequested = false;  // Sample the visible green/blue backdrop.
    bool chromaRestoreAvailable = false;     // Main has a previous sample for this scene.
    bool chromaRestoreRequested = false;
    std::vector<BgEntry> backgrounds;
    bool bgRefreshRequested = false;
    bool bgImportRequested = false;
    std::string bgDeletePath;
    // Stage 6: custom scene presets + boot-restore Softcam check
    std::vector<UserPreset> userPresets;
    std::string activeUserPreset;
    bool presetSaveRequested = false;
    std::string presetSaveName;
    bool presetCreateRequested = false;   // "+" adds a brand-new scene using clean default config
    std::string presetCreateName;
    bool presetDuplicateRequested = false; // "复" clones current scene into a new scene
    std::string presetDuplicateName;
    bool presetRenameRequested = false;   // rename an existing scene
    std::string presetRenameOldPath;
    std::string presetRenameOldName;
    std::string presetRenameNewName;
    std::string presetLoadPath;
    std::string presetLoadName;
    std::string presetDeletePath;
    std::string presetExportPath;
    bool presetImportRequested = false;
    bool cameraReconnecting = false;      // USB auto-reconnect active
    std::string cameraError;              // last camera open/stream error shown on standby card
    bool softcamRegistered = true;
    bool registerSoftcamRequested = false;
    std::vector<LutEntry> luts;
    bool lutRefreshRequested = false;
    bool lutImportRequested = false;
    std::vector<OverlayEntry> overlays;
    bool overlayRefreshRequested = false;
    bool overlayImportRequested = false;
    int outW = 0;            // engine output size, shown in the status pill
    int outH = 0;
    float fps = 0.0f;
    int capW = 1920;         // requested capture size (1080p default)
    int capH = 1080;
    bool restartNeeded = false;  // capture setting changed; needs a restart
    bool saveFailed = false;     // last SaveConfig failed (e.g. read-only folder)
    bool saveSceneFailed = false;  // last SaveUserPreset failed (scene auto-save)
    std::string saveSceneError;    // error message from failed scene save
    bool captureAlive = true;    // false if MF capture thread stopped unexpectedly
    uint64_t frameStamp = 0;     // bumped by the app once per processed frame

    // v5.5: space-key one-click hide / restore all effects
    bool allEffectsHidden = false;
    struct SavedMuteSnapshot {
        bool skin = false, warp = false, makeup = false,
             filter = false, chroma = false, expr = false;
    } savedMute;

    // Hotkey configuration (loaded from config.json, editable in settings page).
    HotkeyConfig hotkeys;
    // Index of the hotkey currently being recorded (-1 = none).
    // 0=toggleHide 1=split 2=mirror 3=grid 4=snapshot 5=crop 6=save
    int recordingHotkey = -1;

    // v5.4.0: autostart, logs shortcut, debounced auto-save indicator, outside-canvas light hint
    bool autoStartEnabled = false;
    bool autoStartToggleRequested = false;
    bool openLogsRequested = false;
    double autoSavedUntilTickMs = 0.0;
    bool lightHintVisible = false;
    std::string lightHintText;
    bool lightHintAcceptRequested = false;
    bool lightHintDismissRequested = false;
};

class PreviewWindow {
public:
    // Custom window message used by a second launch to wake the running window.
    static constexpr UINT kWakeMessage = WM_APP + 2;

    bool Create(const wchar_t* title, int width, int height, bool startHidden,
                const std::string& extraGlyphUtf8 = {});
    void Destroy();

    // Uploads a new preview frame (if frameStamp changed) into the D3D11 textures
    // so the caller can release its frame mutex BEFORE running ImGui/VSync Present.
    void UploadFrame(const uint8_t* rgba, int imgWidth, int imgHeight, const uint8_t* rawRgba,
                     uint64_t frameStamp, bool splitCompare, bool portraitOutput);

    // Renders one UI frame. Returns false when the window has been closed.
    // Both RGBA buffers and their dimensions are in final output orientation.
    // rawRgba is optional and only used when ui.splitCompare is enabled.
    bool Pump(UiState& ui, const uint8_t* rgba, int imgWidth, int imgHeight,
              const uint8_t* rawRgba = nullptr);

    bool ShouldClose() const { return closed_; }
    void ShowFromTray();
    void SetCloseToTray(bool enabled) { closeToTray_ = enabled; }
    bool IsVisibleAndRestored() const;
    bool IsForeground() const;

    // Window handle, used as the owner of modal driver dialogs.
    HWND Handle() const { return hwnd_; }

    // Shared with the standalone hardware window (one D3D11 device).
    ID3D11Device* Device() const { return device_; }
    ID3D11DeviceContext* Context() const { return context_; }

private:
    bool CreateDeviceAndSwapChain(int width, int height);
    void CreateRenderTarget();
    void ReleaseRenderTarget();
    bool EnsureTexture(int width, int height);
    void UpdateTexture(const uint8_t* rgba, int width, int height);
    bool EnsureRawTexture(int width, int height);
    void UpdateRawTexture(const uint8_t* rgba, int width, int height);
    struct StickerThumb {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        int w = 0;
        int h = 0;
        bool tried = false;
    };
    const StickerThumb* GetOrLoadStickerThumb(const std::string& utf8Path);
    void ReleaseStickerThumbs();
    void LoadFonts(float scale, const std::string& extraGlyphUtf8);
    void HandleResize();
    void AddTrayIcon();
    void RemoveTrayIcon();

public:
    // called from the window procedure
    void OnWindowResize() { resizePending_ = true; }
    void OnTrayMessage(LPARAM lParam);
    void OnCommand(WPARAM wParam);
    bool OnCloseRequested();  // returns true if handled by hiding to tray

private:
    HWND                        hwnd_ = nullptr;
    HICON                       icon_ = nullptr;
    ID3D11Device*               device_ = nullptr;
    ID3D11DeviceContext*        context_ = nullptr;
    IDXGISwapChain*             swapChain_ = nullptr;
    ID3D11RenderTargetView*     renderTarget_ = nullptr;
    ID3D11Texture2D*            frameTexture_ = nullptr;
    ID3D11ShaderResourceView*   frameSrv_ = nullptr;
    ID3D11Texture2D*            rawTexture_ = nullptr;
    ID3D11ShaderResourceView*   rawSrv_ = nullptr;
    int                         rawTexWidth_ = 0;
    int                         rawTexHeight_ = 0;
    uint64_t                    lastFrameStamp_ = 0;
    bool                        lastSplitPair_ = false;
    bool                        lastPortraitOutput_ = false;
    float                       moveStartX_ = 0.0f, moveStartY_ = 0.0f;
    int                         texWidth_ = 0;
    int                         texHeight_ = 0;
    int                         clientWidth_ = 0;
    int                         clientHeight_ = 0;
    bool                        resizePending_ = false;
    bool                        closed_ = false;
    bool                        imguiReady_ = false;
    bool                        trayAdded_ = false;
    bool                        closeToTray_ = false;
    bool                        trayBalloonShown_ = false;
    JellyTheme                  theme_;
    ImFont*                     fontBody_ = nullptr;
    ImFont*                     fontSmall_ = nullptr;
    ImFont*                     fontTitle_ = nullptr;
    std::vector<uint16_t>       glyphRanges_;
    std::unordered_map<std::string, StickerThumb> stickerThumbs_;
};