@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM ---- target arch ----
set "ARCH=%~1"
set "GALLIUM_NAME=gallium_wgl"
set "ZLIB_OPT="
set "EMULATED_GUEST="
set "BUILD_ARCH="

if "%ARCH%"=="" set "ARCH=x64"
if /I "%ARCH%"=="x64"   ( set "VCARG=x64"       & set "CROSS=" )            else ^
if /I "%ARCH%"=="arm64" ( set "VCARG=x64_arm64" & set "CROSS=--cross-file ""%~dp0aarch64-cross.txt""" ) else ^
if /I "%ARCH%"=="arm64-x64" (
    set "VCARG=x64"
    set "CROSS=--cross-file ""%~dp0x86_64-cross.txt"""
    set "GALLIUM_NAME=gallium_wgl_x64"
    set "ZLIB_OPT=-Dzlib:default_library=static"
    set "EMULATED_GUEST=1"
    set "BUILD_ARCH=arm64-x64"
    set "ARCH=arm64"
) else (
    echo [build-mesa] ERROR: arch must be x64, arm64, or arm64-x64 ^(got "%ARCH%"^)
    exit /b 2
)

if /I "%ARCH%"=="x64" (
    if /I "%PROCESSOR_ARCHITECTURE%"=="ARM64" set "CROSS=--cross-file ""%~dp0x86_64-cross.txt"""
    if /I "%PROCESSOR_ARCHITEW6432%"=="ARM64" set "CROSS=--cross-file ""%~dp0x86_64-cross.txt"""
)

if not defined BUILD_ARCH set "BUILD_ARCH=%ARCH%"
set "SCRIPT_DIR=%~dp0"
set "SYSTEM_RUNTIME_ARG="
if defined MESA_SYSTEM_RUNTIME set SYSTEM_RUNTIME_ARG=-SystemRuntime "!MESA_SYSTEM_RUNTIME!"
set "BUILD_JOBS="
if defined ASB_BUILD_JOBS set "BUILD_JOBS=-j!ASB_BUILD_JOBS!"
set "OUT_DIR=%SCRIPT_DIR%..\prebuilt\%ARCH%"
set "MANIFEST=%SCRIPT_DIR%..\source-version.json"
set "MESA_REPOSITORY="
set "MESA_TAG="
set "MESA_REVISION="
for /f "delims=" %%i in ('powershell.exe -NoProfile -NonInteractive -Command "(ConvertFrom-Json -InputObject (Get-Content -LiteralPath '%MANIFEST%' -Raw)).repository"') do set "MESA_REPOSITORY=%%i"
for /f "delims=" %%i in ('powershell.exe -NoProfile -NonInteractive -Command "(ConvertFrom-Json -InputObject (Get-Content -LiteralPath '%MANIFEST%' -Raw)).tag"') do set "MESA_TAG=%%i"
for /f "delims=" %%i in ('powershell.exe -NoProfile -NonInteractive -Command "(ConvertFrom-Json -InputObject (Get-Content -LiteralPath '%MANIFEST%' -Raw)).revision"') do set "MESA_REVISION=%%i"
if not defined MESA_REPOSITORY exit /b 1
if not defined MESA_TAG exit /b 1
if not defined MESA_REVISION exit /b 1
if not defined MESA_SRC set "MESA_SRC=%USERPROFILE%\source\repos\asb-mesa"
if not exist "%MESA_SRC%\.git" (
    git clone --depth 1 --branch "%MESA_TAG%" "%MESA_REPOSITORY%" "%MESA_SRC%" || exit /b 1
)
for /f "delims=" %%i in ('git -C "%MESA_SRC%" status --porcelain --untracked-files=no') do (
    echo [build-mesa] ERROR: Mesa source tree has local changes.
    exit /b 1
)
git -C "%MESA_SRC%" show-ref --verify --quiet "refs/tags/%MESA_TAG%"
if errorlevel 1 git -C "%MESA_SRC%" fetch --depth 1 "%MESA_REPOSITORY%" "refs/tags/%MESA_TAG%:refs/tags/%MESA_TAG%" || exit /b 1
git -C "%MESA_SRC%" switch --detach "refs/tags/%MESA_TAG%" || exit /b 1
for /f "delims=" %%i in ('git -C "%MESA_SRC%" rev-parse HEAD') do if /I not "%%i"=="%MESA_REVISION%" exit /b 1
echo [build-mesa] arch=%ARCH%  mesa=%MESA_SRC%  revision=%MESA_REVISION%
for /f "usebackq delims=" %%v in ("%MESA_SRC%\VERSION") do set "MVER=%%v"
for /f "delims=" %%c in ('git -C "%MESA_SRC%" rev-parse HEAD') do set "MESA_COMMIT=%%c"
echo [build-mesa] Mesa version: !MVER!

REM ---- MSVC environment for the target arch (vcvarsall located via vswhere) ----
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSROOT="
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -latest -version "[17.0,18.0)" -products * -property installationPath`) do set "VSROOT=%%i"
set "VCVARS=%VSROOT%\VC\Auxiliary\Build\vcvarsall.bat"
if not exist "%VCVARS%" ( echo [build-mesa] ERROR: vcvarsall.bat not found ^(install VS 2022 Build Tools^) & exit /b 1 )
echo [build-mesa] using %VCVARS% %VCARG%
call "%VCVARS%" %VCARG% 10.0.26100.0 || exit /b 1

REM ---- win_flex/win_bison: the WinGet "Links" entries are symlinks, and
REM      win_bison resolves its data\m4sugar\ relative to argv[0] -- so when
REM      invoked through the alias it fails ("cannot open data/m4sugar/
REM      m4sugar.m4"). ALWAYS put the real WinFlexBison package dir FIRST on
REM      PATH (ahead of the Links alias) so the real exe + its adjacent data\
REM      win. ----
set "FOUND_FB="
for /d %%d in ("%LOCALAPPDATA%\Microsoft\WinGet\Packages\WinFlexBison.win_flex_bison*") do (
    if exist "%%d\win_bison.exe" ( set "PATH=%%d;!PATH!" & set "FOUND_FB=1" )
)
if not defined FOUND_FB (
    where win_flex >nul 2>nul || ( echo [build-mesa] ERROR: WinFlexBison not found ^(winget install WinFlexBison.win_flex_bison^) & exit /b 1 )
)

REM ---- meson launcher (PATH meson, else python -m mesonbuild) ----
if not defined MESON (
    where meson >nul 2>nul && ( set "MESON=meson" ) || ( set "MESON=python -m mesonbuild.mesonmain" )
)
where python >nul 2>nul || ( echo [build-mesa] ERROR: python not on PATH & exit /b 1 )

REM ---- configure. Video/d3d12-encoder are KEPT ON (-Dvideo-codecs=all),
REM      matching Microsoft's shipping build + wsl-mesa. /wd4189 neutralises
REM      the MSVC "unreferenced local" warning the video encoder promotes to
REM      an error; if a warning-as-error still breaks the build, add a (void)
REM      cast on the variable the failure names and re-run. ----
set "BUILD=%MESA_SRC%\build\windows-%BUILD_ARCH%"
%MESON% setup "%BUILD%" "%MESA_SRC%" --reconfigure ^
  -Dbuildtype=release ^
  -Dgallium-drivers=d3d12 ^
  -Dvulkan-drivers=microsoft-experimental ^
  -Dvulkan-manifest-per-architecture=false ^
  -Dgallium-wgl-dll-name=%GALLIUM_NAME% ^
  %ZLIB_OPT% ^
  -Dllvm=disabled ^
  -Dshared-glapi=enabled ^
  -Dopengl=true ^
  -Dgles1=disabled -Dgles2=disabled ^
  -Degl=disabled -Dgbm=disabled -Dglx=disabled ^
  -Dmicrosoft-clc=disabled ^
  -Dvideo-codecs=all ^
  -Db_vscrt=mt ^
  -Dcpp_args=/wd4189 -Dc_args=/wd4189 ^
  --wrap-mode=default ^
  %CROSS%
if errorlevel 1 ( echo [build-mesa] meson setup failed. & exit /b 1 )

REM ---- build (win_flex can intermittently collide on a temp file; one retry) ----
%MESON% compile -C "%BUILD%" %BUILD_JOBS%
if errorlevel 1 (
    echo [build-mesa] first build pass failed; clearing win_flex temp files and retrying once...
    del "%TEMP%\~flex_out*" 2>nul
    %MESON% compile -C "%BUILD%" %BUILD_JOBS%
    if errorlevel 1 (
        echo [build-mesa] build failed. If it stopped on a C4189 warning-as-error in
        echo [build-mesa] d3d12_video_enc.cpp, add "(void) bUsedAsReference;" after its
        echo [build-mesa] declaration and re-run.
        exit /b 1
    )
)

REM ---- collect the trio ----
if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
if defined EMULATED_GUEST (
    copy /Y "%BUILD%\src\gallium\targets\libgl-gdi\opengl32.dll" "%OUT_DIR%\appsandbox-mesa-opengl32-x64.dll" || exit /b 1
    copy /Y "%BUILD%\src\gallium\targets\wgl\gallium_wgl_x64.dll" "%OUT_DIR%\" || exit /b 1
    copy /Y "%BUILD%\src\microsoft\vulkan\vulkan_dzn.dll" "%OUT_DIR%\vulkan_dzn-x64.dll" || exit /b 1
    copy /Y "%WindowsSdkDir%Redist\D3D\x64\dxil.dll" "%OUT_DIR%\appsandbox-mesa-dxil-x64.dll" || exit /b 1
    powershell.exe -NoLogo -NoProfile -Command "$m=Get-Content -Raw '%BUILD%\src\microsoft\vulkan\dzn_icd.json'|ConvertFrom-Json;$m.ICD.library_path='.\vulkan_dzn-x64.dll';$m|ConvertTo-Json -Depth 4|Set-Content -Encoding ASCII '%OUT_DIR%\dzn_icd-x64.json'"
    if errorlevel 1 exit /b 1
    set "BUILDINFO=BUILDINFO-x64"
    goto provenance
)
copy /Y "%BUILD%\src\gallium\targets\libgl-gdi\opengl32.dll" "%OUT_DIR%\"     || exit /b 1
copy /Y "%BUILD%\src\gallium\targets\wgl\gallium_wgl.dll"    "%OUT_DIR%\"     || exit /b 1
set "ZFOUND="
for /r "%BUILD%\subprojects" %%f in (z-1.dll) do ( copy /Y "%%f" "%OUT_DIR%\" >nul && set "ZFOUND=1" )
if not defined ZFOUND ( echo [build-mesa] ERROR: z-1.dll not found under %BUILD%\subprojects & exit /b 1 )
copy /Y "%BUILD%\src\microsoft\vulkan\vulkan_dzn.dll" "%OUT_DIR%\" || exit /b 1
powershell.exe -NoLogo -NoProfile -Command "$m=Get-Content -Raw '%BUILD%\src\microsoft\vulkan\dzn_icd.json'|ConvertFrom-Json;$m.ICD.library_path='.\vulkan_dzn.dll';$m|ConvertTo-Json -Depth 4|Set-Content -Encoding ASCII '%OUT_DIR%\dzn_icd.json'"
if errorlevel 1 exit /b 1
copy /Y "%WindowsSdkDir%Redist\D3D\%ARCH%\dxil.dll" "%OUT_DIR%\" || exit /b 1
if /I "%ARCH%"=="arm64" (
    powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%build-arm64x.ps1" -MesaRuntime "%BUILD%\src\gallium\targets\libgl-gdi\opengl32.dll" -OutputDirectory "%OUT_DIR%" !SYSTEM_RUNTIME_ARG!
    if errorlevel 1 exit /b 1
    if exist "%OUT_DIR%\appsandbox-mesa-opengl32-x64.dll" (
        powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%build-arm64x.ps1" -MesaRuntime "%BUILD%\src\gallium\targets\libgl-gdi\opengl32.dll" -OutputDirectory "%OUT_DIR%" !SYSTEM_RUNTIME_ARG! -MesaRuntimeX64 "%OUT_DIR%\appsandbox-mesa-opengl32-x64.dll" -OutputRuntimeName opengl32-mesa-arm64x.dll
        if errorlevel 1 exit /b 1
    )
)

set "BUILDINFO=BUILDINFO"
:provenance
> "%OUT_DIR%\%BUILDINFO%" echo mesa-version : !MVER!
>>"%OUT_DIR%\%BUILDINFO%" echo mesa-repository : %MESA_REPOSITORY%
>>"%OUT_DIR%\%BUILDINFO%" echo mesa-commit  : !MESA_COMMIT!
>>"%OUT_DIR%\%BUILDINFO%" echo source-tag   : %MESA_TAG%
>>"%OUT_DIR%\%BUILDINFO%" echo arch         : %BUILD_ARCH%
>>"%OUT_DIR%\%BUILDINFO%" echo built-on     : %DATE% %TIME%
>>"%OUT_DIR%\%BUILDINFO%" echo toolchain    : %VCVARS% %VCARG%
>>"%OUT_DIR%\%BUILDINFO%" echo gallium      : d3d12  (video-codecs=all, llvm=disabled, b_vscrt=mt)
>>"%OUT_DIR%\%BUILDINFO%" echo vulkan       : dzn

echo.
echo [build-mesa] DONE (Mesa !MVER!, %ARCH%). Trio in: %OUT_DIR%
dir /b "%OUT_DIR%"
echo [build-mesa] sanity-check:  dumpbin /dependents "%OUT_DIR%\opengl32.dll"
echo [build-mesa]   ^(expect gallium_wgl.dll; NOT opengl32.dll, NOT VCRUNTIME140/MSVCP140^)
endlocal
