@echo off
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Could not find vswhere.exe.
    exit /b 1
)

set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo Could not find Visual Studio with the C++ x86 toolset.
    exit /b 1
)

call "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" >nul
if errorlevel 1 exit /b 1

pushd "%~dp0"
cl /nologo /EHsc /O2 /std:c++17 shaderlab.cpp ..\..\src\model_loader.cpp /I..\..\src /Fe:shaderlab.exe d3d9.lib user32.lib gdi32.lib ole32.lib windowscodecs.lib
set "RC=%errorlevel%"
popd
exit /b %RC%
