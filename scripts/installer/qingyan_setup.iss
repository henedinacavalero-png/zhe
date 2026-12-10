; =============================================================================
; qingyan_setup.iss - Standard Windows Setup Wizard for 清颜相机 (beauty_vcam)
;
; Features:
;   - Modern Chinese setup wizard with custom install path (default Program Files)
;   - Elevates once (admin) to register x64 + x86 DirectShow virtual camera
;     ("清颜相机") machine-wide (HKLM) so BOTH normal & admin apps see it
;   - Cleans legacy "DirectShow Softcam" & stale per-user HKCU shadow entries
;   - Grants Users-Modify permissions on install dir so non-admin users can save
;     config.json, presets, logs, and screenshots seamlessly in Program Files
;   - Preserves existing config.json & presets on upgrade
;   - Registers clean Windows Control Panel ("应用和功能" / "程序和功能") uninstaller
;     that unregisters both 64-bit & 32-bit drivers and cleans autostart entries
; =============================================================================

#ifndef AppVersion
  #define AppVersion "5.5.0"
#endif

#ifndef DistDir
  #define DistDir "..\..\dist"
#endif

#ifndef OutDir
  #define OutDir "..\..\release"
#endif

#ifndef OutBaseName
  #define OutBaseName "清颜相机_v5.5.0_Win64_Setup"
#endif

#define AppName "清颜相机"
#define AppExeName "beauty_vcam.exe"
#define AppPublisher "清颜相机"
#define AppURL "https://github.com/henedinacavalero-png/zhe"

[Setup]
AppId={{7B6E3A91-4C5D-4F2E-9A12-8E5D3B6C4A10}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} v{#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/releases
AppUpdatesURL={#AppURL}/releases
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
DisableWelcomePage=no
DisableDirPage=no
AllowNoIcons=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutDir}
OutputBaseFilename={#OutBaseName}
SetupIconFile=..\..\src\resources\app.ico
UninstallDisplayIcon={app}\{#AppExeName}
UninstallDisplayName={#AppName} v{#AppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern dynamic
AppMutex=Local\BeautyVcam_SingleInstance_v1
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no
VersionInfoVersion={#AppVersion}.0
VersionInfoCompany={#AppPublisher}
VersionInfoDescription={#AppName} Windows 标准安装程序
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}.0

[Languages]
Name: "chinesesimplified"; MessagesFile: "ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"
Name: "autostart"; Description: "{cm:AutoStartProgram,{#AppName}}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Dirs]
; Allow standard (non-admin) users to write config.json, presets, logs, screenshots,
; and imported backgrounds/stickers even when installed in Program Files.
Name: "{app}"; Permissions: users-modify
Name: "{app}\presets"; Permissions: users-modify
Name: "{app}\logs"; Permissions: users-modify
Name: "{app}\screenshots"; Permissions: users-modify
Name: "{app}\backgrounds"; Permissions: users-modify
Name: "{app}\stickers"; Permissions: users-modify

[Files]
; Keep existing user config.json on upgrade; grant users-modify on fresh install.
Source: "{#DistDir}\config.json"; DestDir: "{app}"; Flags: onlyifdoesntexist; Permissions: users-modify
; Ship all remaining runtime files, DLLs, models, stickers, LUTs, drivers, scripts.
Source: "{#DistDir}\*"; DestDir: "{app}"; Excludes: "config.json,logs\*,presets\*,screenshots\*,.sfx_stamp,README_使用说明.txt"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"
Name: "{group}\{cm:UninstallProgram,{#AppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Registry]
; Optional system-wide autostart (works for all Windows accounts on this PC)
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "BeautyVCam"; ValueData: """{app}\{#AppExeName}"" --minimized"; Tasks: autostart; Flags: uninsdeletevalue

[Run]
; 1) Register both 64-bit and 32-bit DirectShow virtual camera ("清颜相机") system-wide (HKLM)
Filename: "{app}\tools\reg_softcam_x64.exe"; Parameters: "register ""{app}\softcam\x64\softcam.dll"""; WorkingDir: "{app}"; StatusMsg: "{cm:StatusRegSoftcam64}"; Flags: runhidden waituntilterminated
Filename: "{app}\tools\reg_softcam_x86.exe"; Parameters: "register ""{app}\softcam\x86\softcam.dll"""; WorkingDir: "{app}"; StatusMsg: "{cm:StatusRegSoftcam86}"; Flags: runhidden waituntilterminated
; 2) Offer to launch the app right after installation as the normal desktop user
Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent runasoriginaluser

[UninstallRun]
; Unregister both 64-bit and 32-bit DirectShow virtual camera filters before removing DLLs
Filename: "{app}\tools\reg_softcam_x64.exe"; Parameters: "unregister ""{app}\softcam\x64\softcam.dll"""; WorkingDir: "{app}"; StatusMsg: "{cm:StatusUnregSoftcam}"; Flags: runhidden waituntilterminated; RunOnceId: "UnregSoftcam64"
Filename: "{app}\tools\reg_softcam_x86.exe"; Parameters: "unregister ""{app}\softcam\x86\softcam.dll"""; WorkingDir: "{app}"; StatusMsg: "{cm:StatusUnregSoftcam}"; Flags: runhidden waituntilterminated; RunOnceId: "UnregSoftcam86"

[Code]
const
  SOFTCAM_CLSID = '{AEF3B972-5FA5-4647-9571-358EB472BC9E}';
  VIDEO_CAT_CLSID = '{860BB310-5D01-11d0-BD3B-00A0C911CE86}';

procedure CleanupLegacyAndShadowRegistry();
begin
  // Remove legacy "DirectShow Softcam" filter names across HKLM & HKCU (64-bit + 32-bit)
  RegDeleteKeyIncludingSubkeys(HKLM64, 'SOFTWARE\Classes\CLSID\' + VIDEO_CAT_CLSID + '\Instance\DirectShow Softcam');
  RegDeleteKeyIncludingSubkeys(HKLM32, 'SOFTWARE\Classes\CLSID\' + VIDEO_CAT_CLSID + '\Instance\DirectShow Softcam');
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\CLSID\' + VIDEO_CAT_CLSID + '\Instance\DirectShow Softcam');
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\WOW6432Node\CLSID\' + VIDEO_CAT_CLSID + '\Instance\DirectShow Softcam');

  // Remove any stale per-user (HKCU) shadow entries so apps always load the freshly
  // installed HKLM system-wide softcam.dll at {app}\softcam\...
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\CLSID\' + SOFTCAM_CLSID);
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\WOW6432Node\CLSID\' + SOFTCAM_CLSID);
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\CLSID\' + VIDEO_CAT_CLSID + '\Instance\清颜相机');
  RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\WOW6432Node\CLSID\' + VIDEO_CAT_CLSID + '\Instance\清颜相机');
end;

procedure CleanupAutostartRegistry();
begin
  RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'BeautyVCam');
  RegDeleteValue(HKLM64, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Run', 'BeautyVcam');
  RegDeleteValue(HKLM64, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Run', 'BeautyVCam');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
  begin
    CleanupLegacyAndShadowRegistry();
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  AppDir: String;
begin
  if CurUninstallStep = usPostUninstall then
  begin
    CleanupLegacyAndShadowRegistry();
    CleanupAutostartRegistry();

    AppDir := ExpandConstant('{app}');
    if (not UninstallSilent) and DirExists(AppDir) then
    begin
      if MsgBox(CustomMessage('RemoveUserDataPrompt'), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
      begin
        DelTree(AppDir + '\presets', True, True, True);
        DelTree(AppDir + '\logs', True, True, True);
        DelTree(AppDir + '\screenshots', True, True, True);
        DeleteFile(AppDir + '\config.json');
        RemoveDir(AppDir);
      end;
    end;
  end;
end;
