@echo off
rem Builds nightsnative.dll (x64) into out\ with Visual Studio 2019 or later (the C++ workload).
setlocal
cd /d "%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (echo Visual Studio with the C++ tools was not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "R=..\..\.."
set "T=%R%\third_party"
if not exist out\obj mkdir out\obj
set "OPT=/nologo /O2 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /D_USE_MATH_DEFINES /w"

rem Musashi's opcode tables, made by its own generator
if not exist out\obj\m68kops.c (
    cl %OPT% /Fe:out\obj\m68kmake.exe /Fo:out\m68kmake.obj %T%\musashi\m68kmake.c || exit /b 1
    out\obj\m68kmake.exe out\obj %T%\musashi\m68k_in.c >nul || exit /b 1
)
set "V=%T%\libvorbis\lib"
set "INC=/I%T%\libogg\include /I%T%\libvorbis\include /I%V% /I%T%\musashi /Iout\obj /I%R%\src\audio /I."
cl %OPT% /c %INC% /Fo:out\obj\ /MP ^
    %T%\libogg\src\bitwise.c %T%\libogg\src\framing.c ^
    %V%\analysis.c %V%\bitrate.c %V%\block.c %V%\codebook.c %V%\envelope.c %V%\floor0.c %V%\floor1.c %V%\info.c ^
    %V%\lookup.c %V%\lpc.c %V%\lsp.c %V%\mapping0.c %V%\mdct.c %V%\psy.c %V%\registry.c %V%\res0.c %V%\sharedbook.c ^
    %V%\smallft.c %V%\synthesis.c %V%\vorbisenc.c %V%\window.c ^
    %T%\musashi\m68kcpu.c %T%\musashi\softfloat\softfloat.c out\obj\m68kops.c || exit /b 1
cl %OPT% /c %INC% /Fo:out\obj\ /std:c++20 /EHsc /FImsvc_compat.h %R%\src\audio\scsp.cpp nightsnative.cpp || exit /b 1
link /nologo /DLL /OUT:out\nightsnative.dll /IMPLIB:out\nightsnative.lib out\obj\*.obj /INCREMENTAL:NO /OPT:REF || exit /b 1
echo built %CD%\out\nightsnative.dll
