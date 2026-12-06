; Hotaru Inno Setup 打包脚本
; 编译: "D:\software\InnoSetup6\ISCC.exe" ltool.iss
; 产物: installer\Hotaru-{#MyAppVersion}-setup.exe（按用户安装到 %LOCALAPPDATA%\Programs\Hotaru，无需管理员）

#define MyAppName "Hotaru"
#define MyAppGuid "{CF203ED4-8238-4B70-BB92-E4E7B2D3BE71}"
#define MyAppVersion "1.1.3"
#define MyAppPublisher "Hotaru"
#define MyAppExeName "Hotaru.exe"

; 正式宿主和 Qt 依赖这些 x64 DLL。缺少时禁止生成安装器。
#if !FileExists(SourcePath + "build\Release\msvcp140.dll") || !FileExists(SourcePath + "build\Release\msvcp140_1.dll") || !FileExists(SourcePath + "build\Release\vcruntime140.dll") || !FileExists(SourcePath + "build\Release\vcruntime140_1.dll")
  #error "Release is missing the x64 Visual C++ runtime. Rebuild Hotaru with the Visual Studio C++ Redistributable files available."
#endif

[Setup]
; 衍生版使用独立标识，避免覆盖上游安装或共用卸载项。
AppId={{#MyAppGuid}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={localappdata}\Programs\{#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
; Qt 6.10 支持 Windows 10 1809（17763）及以上。该范围内 Windows 已自带 ICU。
MinVersion=10.0.17763
OutputDir=installer
OutputBaseFilename=Hotaru-{#MyAppVersion}-setup
SetupIconFile=resources\ltool.ico
; 压缩档位（2026-10-12 实测，payload 71.1MB / 34 个二进制，本机 20 核；括号里是整条
; deliver.ps1 闭环的总耗时）：
;   lzma2/max    solid   9.9 秒 / 21.52 MB   （16.5 秒）—— 最省体积，以前默认就是这个
;   lzma2/max    非 solid 7.9 秒 / 22.02 MB   （14.1 秒）—— 每个文件独立压，多线程吃得更满
;   lzma2/normal solid   6.7 秒 / 22.22 MB   （12.9 秒）—— ★ 现在的默认：比 max 省 3.2 秒，只大 0.7MB
;   lzma2/normal 非 solid 6.5 秒 / 22.43 MB
;   lzma2/fast   solid   2.4 秒 / 26.54 MB   —— 只想快速出一个能装的包：deliver.ps1 -Quick
; 默认选 normal+solid 的理由就一条：安装包是本地装的，多 0.7MB 没人看得见，而每轮闭环
; 少 3.6 秒是每天都摸得到的。要出最小的正式包用 deliver.ps1 -Final（回到 max+solid）。
; CompressionThreads 不用再试了：2026-10-12 用耗时量过（上次是看产物 md5 相同判的"无效"，
; 那只能证明输出确定），不设=10.7 秒、1 线程=20.9 秒、2/4/8/16 全在 10.4~10.5 秒，
; 也就是默认已经吃满多线程。
; payload 也剪不动：按 PE 导入表从 ltool.exe 走一遍闭包，71.1MB 里只有 4.0MB 不在闭包上，
; 而那 4.0MB 全是运行时按目录加载的插件（platforms/qwindows、styles、imageformats、tls）
; 加按需加载的 7zip.dll。当前 Qt 构建使用目标 Windows 提供的系统 ICU。
; 注意别用 #elifdef —— ISPP 6 不认（"Unknown preprocessor directive"，整个编译当场 abort，
; 而 deliver.ps1 那层只看文件在不在，会把它当成"打包成功、体积没变"糊过去），只能嵌套 #ifdef。
#ifdef FINAL
Compression=lzma2/max
#else
    #ifdef QUICK
    Compression=lzma2/fast
    #else
    Compression=lzma2/normal
    #endif
#endif
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#MyAppExeName}
CloseApplications=yes
RestartApplications=no
ChangesEnvironment=no

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "创建桌面快捷方式"; \
    GroupDescription: "附加图标："
Name: "autostart"; Description: "开机自动启动 Hotaru"; \
    GroupDescription: "其他：" ; Flags: unchecked

[Dirs]
; 开箱零插件：安装包不内建任何插件 DLL，保持纯净轻量；运行时在此空目录按需从插件商店拉取
Name: "{app}\ltool-plugins"

[Files]
Source: "build\Release\{#MyAppExeName}"; DestDir: "{app}"; Flags: ignoreversion
; "=" 是历史上一次 shell 重定向打错产生的垃圾文件；genicon.exe 是构建期生成图标的工具，
; 都别跟着 * 一起进包
; qjp2/qwebp/qtiff 是死插件：它们硬导入 jasper.dll / libwebp*.dll / tiff.dll，而这些
; 依赖在 vcpkg 树里根本没装，插件永远加载不了，干净系统上还会弹"缺少 xxx.dll"
; D3Dcompiler_47/dxcompiler/dxil/qtuiotouchplugin 见 CMakeLists 里
; windeployqt 的 --no-system-d*-compiler / --exclude-plugins，这里是挡历史遗留副本的第二道
; captures / recordings：截图/录像的默认落点就是 exe 旁边这两个文件夹，本机自测要是
; 手滑在 build\Release 里跑过一次 F1，别让那几张图跟着安装包出去
; 即使旧构建目录里有系统 ICU，也不能从构建机带到目标机。
Source: "build\Release\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs; \
    Excludes: "=,*.exe,*.lib,*.exp,captures,recordings,data,\icuuc.dll,D3Dcompiler_47.dll,dxcompiler.dll,dxil.dll,qtuiotouchplugin.dll,qjp2.dll,qwebp.dll,qtiff.dll,qoffscreen.dll,ltool-plugins,ltool-plugins\*"

; 默认安装器不含插件；只有显式传入 -DBUNDLE_PLUGINS 才收集额外构建的 DLL。
#ifdef BUNDLE_PLUGINS
Source: "build\Release\ltool-plugins\*.dll"; DestDir: "{app}\ltool-plugins"; Flags: ignoreversion
#endif

; 老版本装出去的无用文件：Inno 不会自动删掉已经不在包里的东西，得点名清理，
; 否则升级完安装目录还是 90MB
[InstallDelete]
Type: files; Name: "{app}\icuuc.dll"; Check: ShouldRemoveLegacyIcu
Type: files; Name: "{app}\D3Dcompiler_47.dll"
Type: files; Name: "{app}\dxcompiler.dll"
Type: files; Name: "{app}\dxil.dll"
Type: files; Name: "{app}\generic\qtuiotouchplugin.dll"
Type: files; Name: "{app}\genicon.exe"
Type: files; Name: "{app}\="
; 上一版把导入库和 .exp 一起收进了包（构建产物躺在 build\Release 里，插件目标每个都留一对），
; Inno 又不会自己删已经不在包里的东西 —— 升级完安装目录还留着那 20 个没用的文件。通配删一遍。
Type: files; Name: "{app}\*.lib"
Type: files; Name: "{app}\*.exp"
Type: files; Name: "{app}\imageformats\qjp2.dll"
Type: files; Name: "{app}\imageformats\qwebp.dll"
Type: files; Name: "{app}\imageformats\qtiff.dll"

[Icons]
Name: "{autoprograms}\{#MyAppName}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
; 先完成开机启动项的写入或迁移，再处理完成页的启动选项。
Filename: "{app}\{#MyAppExeName}"; Parameters: "{code:AutostartSetupArgs}"; \
    Flags: runhidden waituntilterminated
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#MyAppName}}"; \
    Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--remove-autostart"; \
    Flags: runhidden waituntilterminated; RunOnceId: "HotaruRemoveAutostart"

[Messages]
SelectDirDesc=Hotaru 安装位置
SelectDirLabel3=安装程序将把 萤 Hotaru 安装到以下文件夹。
WelcomeLabel2=这将安装 萤 Hotaru 桌面启动器：%nAlt+Space 呼出搜索框，自由固定面板、分页分组与可安装主题。

[Code]
const
  HotaruUninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#MyAppGuid}_is1';
  ReparsePoint = $400;
  InvalidAttributes = $FFFFFFFF;

function GetPathAttributes(const Path: String): Cardinal;
  external 'GetFileAttributesW@kernel32.dll stdcall';
function GetLongPath(const Path: String; Buffer: String; Size: Cardinal): Cardinal;
  external 'GetLongPathNameW@kernel32.dll stdcall';

function ShouldRemoveLegacyIcu: Boolean;
var
  AppDir, InstalledDir, LongAppDir, Dir: String;
  Count, Attr: Cardinal;
begin
  Result := False;
  AppDir := ExpandConstant('{app}');
  if not RegQueryStringValue(HKCU, HotaruUninstallKey, 'InstallLocation', InstalledDir) then
    Exit;
  if not PathSame(AddBackslash(AppDir), AddBackslash(InstalledDir)) or
     not FileExists(AppDir + '\{#MyAppExeName}') then
    Exit;

  { 使用长路径比较，避免将 Windows 目录的短文件名误认为应用目录。 }
  SetLength(LongAppDir, 32768);
  Count := GetLongPath(AppDir, LongAppDir, Length(LongAppDir));
  if (Count = 0) or (Count >= Length(LongAppDir)) then
    Exit;
  SetLength(LongAppDir, Count);
  if PathStartsWith(AddBackslash(LongAppDir), AddBackslash(ExpandConstant('{win}')), True) then
    Exit;

  Attr := GetPathAttributes(AppDir + '\icuuc.dll');
  if (Attr = InvalidAttributes) or ((Attr and ReparsePoint) <> 0) then
    Exit;

  { 应用目录及其父目录不能通过目录联接指向其他位置。 }
  Dir := RemoveBackslashUnlessRoot(AppDir);
  while not PathSame(Dir, AddBackslash(ExtractFileDrive(Dir))) do
  begin
    Attr := GetPathAttributes(Dir);
    if (Attr = InvalidAttributes) or ((Attr and ReparsePoint) <> 0) then
      Exit;
    Dir := ExtractFileDir(Dir);
  end;
  Result := True;
end;

function AutostartSetupArgs(Param: String): String;
begin
  if WizardIsTaskSelected('autostart') then
    Result := '--setup-autostart'
  else
    Result := '--migrate-autostart';
end;

