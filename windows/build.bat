@echo off
setlocal enabledelayedexpansion

set "SCRIPT_DIR=%~dp0"
set "SRC_DIR=%SCRIPT_DIR%src"
set "BIN_DIR=%SCRIPT_DIR%bin"

if not exist "%BIN_DIR%" mkdir "%BIN_DIR%"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VCVARS="

if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)

if "%VCVARS%"=="" (
    where cl.exe >nul 2>nul
    if errorlevel 1 (
        echo ERROR: Visual Studio C/C++ x64 build tools not found.
        echo Install Visual Studio or Build Tools for Visual Studio with the Desktop C++ workload.
        exit /b 1
    )
) else (
    call "%VCVARS%" >nul
    if errorlevel 1 exit /b 1
)

echo Building mc-ha-agent.exe...
cl /nologo /TC /std:c17 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   "%SRC_DIR%\mc_ha_agent.c" /Fo:"%BIN_DIR%\mc_ha_agent.obj" /Fe:"%BIN_DIR%\mc-ha-agent.exe" ^
   /link ws2_32.lib advapi32.lib wtsapi32.lib userenv.lib
if errorlevel 1 exit /b 1

echo Building mc-ha-tray.exe...
cl /nologo /TC /std:c17 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   "%SRC_DIR%\mc_ha_tray.c" /Fo:"%BIN_DIR%\mc_ha_tray.obj" /Fe:"%BIN_DIR%\mc-ha-tray.exe" ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo Compiling setup resources...
rc /nologo /fo "%BIN_DIR%\mc_ha_setup.res" "%SRC_DIR%\mc_ha_setup.rc"
if errorlevel 1 exit /b 1

echo Building win-ha-agent-setup.exe...
cl /nologo /TC /std:c17 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   "%SRC_DIR%\mc_ha_setup.c" /Fo:"%BIN_DIR%\mc_ha_setup.obj" /Fe:"%BIN_DIR%\win-ha-agent-setup.exe" ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:NO "%BIN_DIR%\mc_ha_setup.res" ws2_32.lib advapi32.lib user32.lib gdi32.lib shell32.lib comctl32.lib bcrypt.lib wtsapi32.lib
if errorlevel 1 exit /b 1

del /q "%BIN_DIR%\mc_ha_agent.obj" "%BIN_DIR%\mc_ha_tray.obj" "%BIN_DIR%\mc_ha_setup.obj" "%BIN_DIR%\mc_ha_setup.res" 2>nul
echo Build succeeded:
echo   %BIN_DIR%\mc-ha-agent.exe
echo   %BIN_DIR%\mc-ha-tray.exe
echo   %BIN_DIR%\win-ha-agent-setup.exe
