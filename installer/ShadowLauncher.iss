; SPDX-License-Identifier: AGPL-3.0-or-later
; Shadow Launcher 安装包脚本（Inno Setup 6）
;
; 正常用法：交给 tools/build-installer.ps1 调用，它会从 src/version.h 读版本号并传：
;   ISCC.exe /DAppVersion=2.0.0 /DDisplayVersion=v2.0.0 /DFileVersion=2.0.0.0
;            /DSrcDir=<clean staging> /DOutputDir=<dist> /DSetupIcon=<resources\app.ico>
;            installer\ShadowLauncher.iss
; 直接双击 .iss 也能编译，但会用到下面 #ifndef 的兜底值（版本可能是旧的）。
;
; ---------------------------------------------------------------------------
; 为什么「只能按当前用户装、且安装目录不给改」
;   · 启动器把协议同意标记 agreement_consent.txt 写在 exe 同目录
;     （src/backend/shadow_backend.cpp 的 agreementConsentPath）；
;   · 默认游戏目录也是 exe 旁的 .minecraft
;     （src/backend/minecraft_folder_backend.cpp）；
;   · SLUpdater 自更新是直接往安装目录覆盖文件，且没有提权路径
;     （update/SLUpdater.cpp）。
;   这三件事在 Program Files 下都会因为无写权限而失败，所以安装目录固定为
;   %LOCALAPPDATA%\Programs\ShadowLauncher（PrivilegesRequired=lowest，不弹 UAC）。
;   要改成机器级安装，必须先给 SLUpdater 补提权与写权限方案，不能只改这里。
; ---------------------------------------------------------------------------

#ifndef AppName
  #define AppName "Shadow Launcher"
#endif
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef DisplayVersion
  #define DisplayVersion "v" + AppVersion
#endif
#ifndef FileVersion
  #define FileVersion AppVersion + ".0"
#endif
#ifndef SrcDir
  #define SrcDir "..\dist\ShadowLauncher"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif
#ifndef SetupIcon
  #define SetupIcon "..\resources\app.ico"
#endif

[Setup]
; AppId 是卸载/升级识别键，一旦发布就不能再改（改了会变成两个可并存的程序）。
AppId={{8E4B1C7A-3D2F-4A6B-9C1E-5F7A2B9D0C31}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#DisplayVersion}
AppPublisher=ShadowLauncher Dev Team
AppPublisherURL=https://shadowlauncher.cn
AppSupportURL=https://shadowlauncher.cn
AppUpdatesURL=https://shadowlauncher.cn
VersionInfoVersion={#FileVersion}
VersionInfoCompany=ShadowLauncher Dev Team
VersionInfoDescription={#AppName} 安装程序
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}

DefaultDirName={localappdata}\Programs\ShadowLauncher
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763

OutputDir={#OutputDir}
OutputBaseFilename=ShadowLauncher-Setup-{#DisplayVersion}-win64
SetupIconFile={#SetupIcon}
UninstallDisplayIcon={app}\ShadowLauncher.exe
UninstallDisplayName={#AppName} {#DisplayVersion}
Compression=lzma2/ultra64
SolidCompression=yes
LZMAUseSeparateProcess=yes
WizardStyle=modern
AllowNoIcons=yes
; 语言：固定中文向导，不弹语言选择框。
;   开发机实测两次：UI 语言 en-US 时，默认检测（auto）弹英文选择框；改成
;   LanguageDetectionMethod=locale 后又按用户语言判成英文。产品面向中文用户，
;   所以直接固定取列表第一项（简体中文）；需要英文向导时给安装包加 /LANG=en。
LanguageDetectionMethod=none
ShowLanguageDialog=no
; 装/卸时若启动器还开着，让 Windows Restart Manager 先把它关掉（不自动重启）。
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "zhcn"; MessagesFile: "ChineseSimplified.isl"
Name: "en"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
zhcn.CreateDesktopIcon=创建桌面快捷方式
zhcn.AdditionalIcons=附加任务：
zhcn.LaunchProgram=立即运行 %1
en.CreateDesktopIcon=Create a &desktop shortcut
en.AdditionalIcons=Additional shortcuts:
en.LaunchProgram=Launch %1 now

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
; Excludes 是双保险：staging 正常情况下由 tools/pack-release.ps1 全新生成，
; 但开发机跑过一次启动器就会在 staging 里留下 _update / logs / .minecraft，
; 以及 agreement_consent.txt、versions.json 这类「本机状态」。这些东西进包会
; 让新用户跳过协议页、或带上别人的存档。
Source: "{#SrcDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs; Excludes: "agreement_consent.txt,versions.json,*.exp,*.lib,_update\*,_update,.minecraft\*,.minecraft,logs\*,logs"

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\ShadowLauncher.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\ShadowLauncher.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\ShadowLauncher.exe"; WorkingDir: "{app}"; Description: "{cm:LaunchProgram,{#StringChange(AppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
; 自更新与运行日志是纯机器状态，卸载时清掉；用户数据（配置 / 存档）一律不碰。
Type: filesandordirs; Name: "{app}\_update"
Type: filesandordirs; Name: "{app}\logs"

[Code]
// 卸载时问一次要不要连本地配置一起删。默认「否」，静默卸载直接保留。
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ConfigDir: String;
begin
  if CurUninstallStep = usPostUninstall then
  begin
    if UninstallSilent then
      exit;
    ConfigDir := GetEnv('APPDATA') + '\ShadowTeam\Shadow Launcher';
    if DirExists(ConfigDir) then
      if MsgBox('是否同时删除本地配置、登录令牌与壁纸缓存？' + #13#10 + #13#10 +
                ConfigDir + #13#10 + #13#10 +
                '选「否」只卸载程序，下次装回来配置还在。游戏存档与 .minecraft 不会被删除。',
                mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
        DelTree(ConfigDir, True, True, True);
  end;
end;
