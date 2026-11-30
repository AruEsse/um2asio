@echo off
rem Builds um2asio64.dll, um2asio32.dll and um2test.exe into .\bin
setlocal
set VS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build
set ROOT=%~dp0
set "PATH=%PATH%;C:\Program Files (x86)\Microsoft Visual Studio\Installer"
if not exist "%ROOT%bin" mkdir "%ROOT%bin"
if not exist "%ROOT%obj" mkdir "%ROOT%obj"

call :build x64 64 || exit /b 1
call :build x86 32 || exit /b 1
echo BUILD OK
exit /b 0

:build
setlocal
call "%VS%\vcvarsall.bat" %1 >nul || exit /b 1
set O=%ROOT%obj\%1
if not exist "%O%" mkdir "%O%"
set CFLAGS=/nologo /O2 /W4 /EHsc /MT /std:c++17 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DISOLATION_AWARE_ENABLED=1 /wd4100
rc /nologo /i "%ROOT%src" /fo "%O%\um2asio.res" "%ROOT%src\um2asio.rc" || exit /b 1
cl %CFLAGS% /Fo"%O%\\" /c "%ROOT%src\usbdev.cpp" "%ROOT%src\engine.cpp" "%ROOT%src\settings.cpp" "%ROOT%src\driver.cpp" || exit /b 1
link /nologo /DLL /DEF:"%ROOT%src\um2asio.def" /OUT:"%ROOT%bin\um2asio%2.dll" "%O%\usbdev.obj" "%O%\engine.obj" "%O%\settings.obj" "%O%\driver.obj" "%O%\um2asio.res" || exit /b 1
if "%1"=="x64" (
  cl %CFLAGS% /Fo"%O%\\" /Fe"%ROOT%bin\um2test.exe" "%ROOT%tools\um2test.cpp" "%O%\usbdev.obj" "%O%\engine.obj" || exit /b 1
  cl %CFLAGS% /Fo"%O%\\" /Fe"%ROOT%bin\asiohost.exe" "%ROOT%tools\asiohost.cpp" ole32.lib user32.lib || exit /b 1
)
endlocal
exit /b 0
