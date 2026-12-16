@echo off
rem Builds build\SmoothCompoundBlur.aex (x64) with MSVC, no Visual Studio project needed.
rem   build.bat           - build plug-in
rem   build.bat test      - build + run CPU harness and compare against test\ref (macOS output, if present)
rem The AE SDK is not in the repo: set AE_SDK to its Examples folder (Headers, Util, Resources),
rem or put those folders into .\sdk next to this file.
rem   build.bat install   - build + copy into AE's shared plug-ins folder (run as Administrator)
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
)
where cl >nul 2>nul
if errorlevel 1 (
  echo MSVC not found. Install "Build Tools for Visual Studio" with the "Desktop development with C++" workload.
  exit /b 1
)

if defined AE_SDK (set "SDK=%AE_SDK%") else (set "SDK=%~dp0sdk")
if not exist "%SDK%\Headers" (
  echo AE SDK not found in "%SDK%". Set AE_SDK to the SDK Examples folder.
  exit /b 1
)
set INC=/I"%SDK%\Headers" /I"%SDK%\Headers\SP" /I"%SDK%\Util" /I"%SDK%\Resources"
if not exist build mkdir build

rem PiPL resource: .r -> preprocess -> PiPLtool -> .rrc -> preprocess -> .rc -> .res
cl /nologo /I"%SDK%\Headers" /EP SmoothCompoundBlurPiPL.r > build\PiPL.rr || exit /b 1
"%SDK%\Resources\PiPLtool.exe" build\PiPL.rr build\PiPL.rrc || exit /b 1
cl /nologo /D "MSWindows" /EP build\PiPL.rrc > build\PiPL.rc || exit /b 1
rc /nologo /fo build\PiPL.res build\PiPL.rc || exit /b 1

cl /nologo /std:c++17 /O2 /fp:fast /EHsc /MT /W3 /DNOMINMAX /DWIN32 /D_WINDOWS %INC% ^
  /LD SmoothCompoundBlur.cpp build\PiPL.res /Fobuild\ /Fe:build\SmoothCompoundBlur.aex /link /NOLOGO || exit /b 1
echo Built build\SmoothCompoundBlur.aex

rem keep a ready-to-install copy in Release\win (Release/mac holds the macOS .plugin)
if not exist Release\win mkdir Release\win
copy /y build\SmoothCompoundBlur.aex Release\win\ >nul || exit /b 1

if /i "%1"=="test" (
  cl /nologo /std:c++17 /O2 /fp:fast /EHsc /DNOMINMAX /DWIN32 /D_WINDOWS %INC% /I. test\harness.cpp /Fobuild\ /Fe:build\harness.exe || exit /b 1
  cl /nologo /std:c++17 /O2 /EHsc test\compare.cpp /Fobuild\ /Fe:build\compare.exe || exit /b 1
  if not exist build\test mkdir build\test
  pushd build\test
  ..\harness.exe 960 540 60 || (popd & exit /b 1)
  if exist ..\..\test\ref\out_q1.ppm (
    for %%q in (1 2 3) do ..\compare.exe out_q%%q.ppm ..\..\test\ref\out_q%%q.ppm || (popd & exit /b 1)
  ) else (
    echo No reference images in test\ref: harness ran, comparison skipped.
  )
  popd
)

if /i not "%1"=="install" goto :eof
rem AE scans the shared folder named by CommonPluginInstallPath in the registry (it can be moved from the default)
set "DEST=%CommonProgramFiles%\Adobe\Plug-ins\7.0\MediaCore"
for /f "tokens=2,*" %%a in ('reg query "HKLM\SOFTWARE\Adobe\After Effects" /s /v CommonPluginInstallPath 2^>nul ^| findstr /i CommonPluginInstallPath') do set "DEST=%%b"
for %%d in ("%DEST%\.") do set "DEST=%%~fd\GV"
if not exist "%DEST%" mkdir "%DEST%" || exit /b 1
copy /y build\SmoothCompoundBlur.aex "%DEST%\" || exit /b 1
echo Installed to %DEST% (restart After Effects)
