; moLink Windows installer (Inno Setup 6).
;
; Build with:
;   ISCC.exe /DAppVersion=0.12.66 \
;            /DPkgDir=C:\path\to\staged\pkg \
;            /DOutputDir=C:\path\to\build\package \
;            installer.iss
;
; The staged directory comes from stage.sh. The installer runs elevated so it
; can add a Windows Firewall rule for molink-core.exe. The core is loopback-only
; by default; when LAN access is enabled in Security it binds 0.0.0.0, and
; Windows otherwise blocks inbound connections. The taskbar icon and the desktop
; shortcut both use the icon embedded in moLink.exe. The portable build cannot
; add a rule; Windows prompts on first LAN listen instead.

#ifndef AppVersion
  #define AppVersion "0.12.99"
#endif
#ifndef PkgDir
  #error PkgDir must point at the staged package directory
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif
#ifndef LangFile
  #define LangFile "ChineseSimplified.isl"
#endif

#define AppName "moLink"
; The native Direct2D shell is packaged from the same staged tree with
; /DAppExeName=moLink-native.exe and its own output name.
#ifndef AppExeName
  #define AppExeName "moLink.exe"
#endif
; A nested {#...} inside a #define is expanded only once, so
; "moLink-{#AppVersion}-..." would keep the literal braces in the filename
; when OutputName itself is used with {#OutputName}. Concatenate at define
; time instead; the workflow also passes an explicit OutputName.
#ifndef OutputName
  #define OutputName "moLink-" + AppVersion + "-setup-x64"
#endif
#define AppId "{{B2D9F7D4-6C38-4E7A-9A4B-0B5E8C3F1A72}"

; Native / Win7 builds pass:
;   /DAppExeName=moLink-native.exe /DArchAllowed=x86compatible /DNoInstall64Mode=1
;   /DOutputName=moLink-<ver>-native-setup-x86 /DNoService=1
; x86compatible (not x86) is deliberate: the 32-bit Win7 package runs under
; WoW64 on Windows 7 x64 and Windows 10/11 x64, and must be installable there.
#ifndef Install64Mode
  #define Install64Mode "x64"
#endif

[Setup]
AppId={#AppId}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=moLink Contributors
AppPublisherURL=https://github.com/Antruly/molink
AppSupportURL=https://github.com/Antruly/molink
AppUpdatesURL=https://github.com/Antruly/molink/releases
DefaultDirName={autopf}\moLink
DefaultGroupName=moLink
DisableProgramGroupPage=yes
PrivilegesRequired=admin
; The x64 packages are built against the MSVC/UCRT runtime and import Win8+
; APIs (CreateFile2), so they refuse Windows 7 with a clear message instead of
; installing and then failing with "entry point not found". Windows 7 (x86 and
; x64) uses the x86 native package, which is msvcrt-based and target 6.1.
#ifndef NoInstall64Mode
MinVersion=6.2
#else
MinVersion=6.1sp1
#endif
#ifndef ArchAllowed
  #define ArchAllowed "x64"
#endif
ArchitecturesAllowed={#ArchAllowed}
#ifndef NoInstall64Mode
ArchitecturesInstallIn64BitMode={#Install64Mode}
#endif
OutputDir={#OutputDir}
OutputBaseFilename={#OutputName}
SetupIconFile={#PkgDir}\molink.ico
UninstallDisplayIcon={app}\{#AppExeName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "chinesesimplified"; MessagesFile: "{#LangFile}"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"
Name: "firewall"; Description: "Allow moLink through Windows Firewall (all network profiles)"; GroupDescription: "Network access"
#ifndef NoService
Name: "service"; Description: "安装 moLink 后台服务（支持锁屏/登录页远程）"; GroupDescription: "后台服务"; Flags: checkedonce
#endif

[Files]
Source: "{#PkgDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
#ifndef NoService
; Older releases registered moLinkSession against binaries in
; {commonappdata}\moLink\service and nothing ever refreshed them. An upgrade
; would then leave the old service build in place: the registered image is
; stale, so `sc start` answers error 1053 ("did not respond to the start
; request in time") and the shell reports "The background service is not
; running" even on a fresh install. Copy the current binaries over them.
Source: "{#PkgDir}\molink-service.exe"; DestDir: "{commonappdata}\moLink\service"; Flags: ignoreversion
Source: "{#PkgDir}\molink-helper.exe"; DestDir: "{commonappdata}\moLink\service"; Flags: ignoreversion
; The service is a dynamic executable: without uvcpp.dll, msvcp140.dll and
; friends next to it, the process dies before it reaches
; StartServiceCtrlDispatcher, and the SCM only sees a timeout (error 1053,
; "did not respond to the start request in time"). Copy the whole DLL set the
; app directory carries, not just the two binaries.
Source: "{#PkgDir}\*.dll"; DestDir: "{commonappdata}\moLink\service"; Flags: ignoreversion
#endif

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"; AppUserModelID: "com.molink.desktop"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"; Tasks: desktopicon; AppUserModelID: "com.molink.desktop"

[Run]
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""moLink"""; Flags: runhidden; Tasks: firewall
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""moLink"" dir=in action=allow program=""{app}\molink-core.exe"" profile=any enable=yes"; Flags: runhidden; Tasks: firewall
#ifndef NoService
; The service holds its own image open; stop it and kill the helper before the
; new binaries land, otherwise the copy is skipped (sharing violation) and the
; stale build keeps running.
Filename: "{sys}\sc.exe"; Parameters: "stop moLinkSession"; Flags: runhidden
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM molink-service.exe"; Flags: runhidden
; No "Tasks: service" here: that task carries Flags: checkedonce, so on an
; upgrade it is unchecked and the --install step is skipped entirely - the
; service never comes back after a manual uninstall or a fresh image. The
; service has to be registered whenever the component is built.
Filename: "{app}\molink-service.exe"; Parameters: "--install"; Flags: runhidden waituntilterminated
#endif
Filename: "{app}\{#AppExeName}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/F /T /IM moLink.exe"; Flags: runhidden; RunOnceId: "KillShell"
Filename: "{sys}\taskkill.exe"; Parameters: "/F /T /IM moLink-native.exe"; Flags: runhidden; RunOnceId: "KillNativeShell"
Filename: "{sys}\taskkill.exe"; Parameters: "/F /T /IM molink-core.exe"; Flags: runhidden; RunOnceId: "KillCore"
#ifndef NoService
Filename: "{app}\molink-service.exe"; Parameters: "--uninstall"; Flags: runhidden waituntilterminated
#endif
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""moLink"""; Flags: runhidden

[Code]
// The shell hides to the tray on WM_CLOSE, so Windows' Restart Manager cannot
// close it and Setup eventually asks the user to close a program that never
// goes away. Kill the tray app and the core outright before replacing files.
// The native build's shell is moLink-native.exe: without killing it too, the
// upgrade of a running native install fails with "DeleteFile 失败；错误代码 5"
// once Setup reaches that exe (Restart Manager cannot help across sessions).
procedure StopRunningApp();
var
  Code: Integer;
begin
  Exec(ExpandConstant('{sys}\sc.exe'), 'stop moLinkSession', '', SW_HIDE,
       ewWaitUntilTerminated, Code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /T /IM moLink.exe', '',
       SW_HIDE, ewWaitUntilTerminated, Code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /T /IM moLink-native.exe', '',
       SW_HIDE, ewWaitUntilTerminated, Code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /T /IM molink-core.exe', '',
       SW_HIDE, ewWaitUntilTerminated, Code);
  // The session service holds its own image open. Without this it is still
  // running when [Files] copies the new build into {commonappdata}\moLink\
  // service, the copy is skipped with a sharing violation, and the stale
  // binary keeps answering "error 1053" to every start request.
  Exec(ExpandConstant('{sys}\sc.exe'), 'stop moLinkSession', '', SW_HIDE,
       ewWaitUntilTerminated, Code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /T /IM molink-service.exe', '',
       SW_HIDE, ewWaitUntilTerminated, Code);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopRunningApp();
  Result := '';
end;
