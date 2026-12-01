; Inno Setup 6 script for nnStream Windows Streaming Host (x64)
; Build via: packaging\windows\build-win-installer.ps1

#ifndef AppVersion
  #define AppVersion "0.2.1"
#endif

#ifndef HostExePath
  #define HostExePath "..\..\host-win\build\nnstream-host.exe"
#endif

#ifndef DriversRoot
  #define DriversRoot "..\..\third_party\drivers"
#endif

#ifndef OutputDir
  #define OutputDir "..\..\dist"
#endif

[Setup]
AppId={{3B8C4F2A-7D19-4A6E-9B52-6F1C8E3D4A90}
AppName=nnStream Host
AppVersion={#AppVersion}
AppVerName=nnStream Host {#AppVersion}
AppPublisher=nnStream
DefaultDirName={autopf}\nnStream
DefaultGroupName=nnStream
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
SetupIconFile=..\..\host-win\res\nnstream.ico
UninstallDisplayIcon={app}\nnstream-host.exe
UninstallDisplayName=nnStream Host
OutputDir={#OutputDir}
OutputBaseFilename=nnStream-Host-Setup-{#AppVersion}-x64
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
CloseApplications=no
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Types]
Name: "full"; Description: "Standard installation (Host service & tray, no virtual drivers)"
Name: "compact"; Description: "Host service only (no tray, no virtual drivers)"
Name: "custom"; Description: "Custom installation (optionally add the virtual drivers)"; Flags: iscustom

[Components]
Name: "core"; Description: "nnStream Host Service & System Tray (AMD AMF / Intel QSV / NVIDIA NVENC)"; Types: full compact custom; Flags: fixed
Name: "zakovdd"; Description: "ZakoVDD Virtual Display Driver (4K/5K 120Hz HDR, no Test Signing Mode)"; Types: custom
Name: "vigembus"; Description: "ViGEmBus Virtual Xbox 360 Controller Driver (WHQL signed)"; Types: custom

[Tasks]
Name: "autostart"; Description: "Start nnStream Windows Service automatically at boot"; GroupDescription: "Service Options:"; Components: core
Name: "trayautostart"; Description: "Launch nnStream tray icon automatically on Windows login"; GroupDescription: "Service Options:"; Components: core
Name: "desktopicon"; Description: "Create a desktop shortcut"; GroupDescription: "Shortcuts:"; Flags: unchecked

[Files]
Source: "{#HostExePath}"; DestDir: "{app}"; Flags: ignoreversion; Components: core
Source: "manage-drivers.ps1"; DestDir: "{app}\scripts"; Flags: ignoreversion; Components: core
Source: "vdd_settings.template.xml"; DestDir: "{app}\drivers\ZakoVDD"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD\ZakoVDD.inf"; DestDir: "{app}\drivers\ZakoVDD"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD\ZakoVDD.dll"; DestDir: "{app}\drivers\ZakoVDD"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD\ZakoVDD.cat"; DestDir: "{app}\drivers\ZakoVDD"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD-win10\ZakoVDD.inf"; DestDir: "{app}\drivers\ZakoVDD-win10"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD-win10\ZakoVDD.dll"; DestDir: "{app}\drivers\ZakoVDD-win10"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ZakoVDD-win10\ZakoVDD.cat"; DestDir: "{app}\drivers\ZakoVDD-win10"; Flags: ignoreversion; Components: zakovdd
Source: "{#DriversRoot}\ViGEmBus\ViGEmBus_1.22.0_x64_x86_arm64.exe"; DestDir: "{app}\drivers\ViGEmBus"; Flags: ignoreversion; Components: vigembus

[Icons]
Name: "{group}\nnStream Host"; Filename: "{app}\nnstream-host.exe"
Name: "{group}\Uninstall nnStream Host"; Filename: "{uninstallexe}"
Name: "{autodesktop}\nnStream Host"; Filename: "{app}\nnstream-host.exe"; Tasks: desktopicon

[Registry]
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "nnStream-tray"; ValueData: """{app}\nnstream-host.exe"" --tray"; Flags: uninsdeletevalue; Tasks: trayautostart

[Run]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\manage-drivers.ps1"" -Action ConfigureFirewall -InstallDir ""{app}"""; StatusMsg: "Configuring Windows Firewall (TCP 48990 / UDP 48991)..."; Flags: runhidden waituntilterminated; Components: core
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\manage-drivers.ps1"" -Action InstallZakoVDD -InstallDir ""{app}"""; StatusMsg: "Installing ZakoVDD Virtual Display Driver..."; Flags: runhidden waituntilterminated; Components: zakovdd
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\manage-drivers.ps1"" -Action InstallViGEmBus -InstallDir ""{app}"""; StatusMsg: "Installing ViGEmBus Virtual Gamepad Driver..."; Flags: runhidden waituntilterminated; Components: vigembus
Filename: "{app}\nnstream-host.exe"; Parameters: "--install-service"; StatusMsg: "Installing and starting nnStream Windows Service..."; Flags: runhidden waituntilterminated; Tasks: autostart
Filename: "{app}\nnstream-host.exe"; Parameters: "--install-service-manual"; StatusMsg: "Installing and starting nnStream Windows Service (manual startup)..."; Flags: runhidden waituntilterminated; Tasks: not autostart
Filename: "{app}\nnstream-host.exe"; Parameters: "--tray"; Description: "Launch nnStream tray icon"; Flags: nowait postinstall skipifsilent runasoriginaluser

[UninstallRun]
Filename: "{app}\nnstream-host.exe"; Parameters: "--uninstall-service"; Flags: runhidden waituntilterminated; RunOnceId: "UninstallnnStreamService"
Filename: "taskkill.exe"; Parameters: "/F /IM nnstream-host.exe"; Flags: runhidden waituntilterminated; RunOnceId: "KillnnStreamProcesses"
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\manage-drivers.ps1"" -Action RemoveFirewall -InstallDir ""{app}"""; Flags: runhidden waituntilterminated; RunOnceId: "RemovennStreamFirewall"
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\manage-drivers.ps1"" -Action UninstallZakoVDD -InstallDir ""{app}"""; Flags: runhidden waituntilterminated; Check: ShouldRemoveZakoVddOnUninstall; RunOnceId: "UninstallnnStreamZakoVdd"

[UninstallDelete]
Type: files; Name: "{app}\host.log"
Type: files; Name: "{app}\service.log"
Type: files; Name: "{app}\drivers\ZakoVDD\vdd_settings.xml"

[Code]
var
  RemoveZakoVddOnUninstall: Boolean;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  ResultCode: Integer;
begin
  Result := '';
  // Stop existing service and tray instances cleanly before replacing nnstream-host.exe.
  Exec('sc.exe', 'stop nnStreamService', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(600);
  Exec('taskkill.exe', '/F /IM nnstream-host.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(400);
end;

function InitializeUninstall(): Boolean;
begin
  Result := True;
  RemoveZakoVddOnUninstall := False;
  if not UninstallSilent then begin
    if MsgBox(
      'Also remove the ZakoVDD virtual display driver?' + #13#10 + #13#10 +
      'Choose "No" if another streaming app (such as Sunshine/Apollo) shares ZakoVDD.',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
    begin
      RemoveZakoVddOnUninstall := True;
    end;
  end;
end;

function ShouldRemoveZakoVddOnUninstall(): Boolean;
begin
  Result := RemoveZakoVddOnUninstall;
end;
