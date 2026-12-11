@echo off
rem Builds build\kumowall.exe with MSVC and puts everything you need next to it.
rem Finds Visual Studio via vswhere if cl isn't on PATH.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
where cl >nul 2>nul
if not errorlevel 1 goto build
for /f "usebackq tokens=*" %%i in (`call "%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
:build
if not exist build mkdir build
rc /nologo /fo build\kumowall.res src\kumowall.rc || exit /b 1
cl /nologo /std:c++17 /O2 /GL /Gy /GS- /EHs-c- /GR- /MT /W3 /DUNICODE /D_UNICODE ^
   /Fobuild\ src\main.cpp build\kumowall.res /Fe:build\kumowall.exe ^
   /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\kumowall.manifest || exit /b 1
rem Optional: sign the exe so people can check a download really came from you. Set KUMOWALL_SIGN_CERT
rem to the SHA-1 thumbprint of your code-signing certificate (installed in your Windows certificate store).
if defined KUMOWALL_SIGN_CERT (
   signtool sign /sha1 %KUMOWALL_SIGN_CERT% /fd sha256 /tr http://timestamp.digicert.com /td sha256 ^
      /d kumowall /du https://github.com/yingjiahang/kumowall build\kumowall.exe || exit /b 1
)
if exist assets\clouds.mp4 copy /y assets\clouds.mp4 build\ >nul
copy /y set-wallpaper.bat build\ >nul
endlocal
