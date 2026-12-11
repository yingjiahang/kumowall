@echo off
rem  kumowall - set your wallpaper
rem  Drag a video onto this file, or double-click it and paste a path.
setlocal
set "KUMO=%~dp0kumowall.exe"
if not exist "%KUMO%" (
  echo Can't find kumowall.exe next to this file. Keep them in the same folder.
  pause
  exit /b 1
)

set "VIDEO=%~1"
if "%VIDEO%"=="" (
  echo.
  echo   kumowall - pick a new wallpaper
  echo.
  set /p "VIDEO=  Drag a video here (or paste its path) and press Enter: "
)
rem nothing typed: just leave (and skip the quote-stripping, which breaks on an empty value)
if not defined VIDEO exit /b 0
rem strip quotes that drag-and-drop adds
set "VIDEO=%VIDEO:"=%"
if "%VIDEO%"=="" exit /b 0
if not exist "%VIDEO%" (
  echo   Couldn't find "%VIDEO%"
  pause
  exit /b 1
)

start "" "%KUMO%" "%VIDEO%"
echo   Wallpaper set to: "%VIDEO%"
timeout /t 2 >nul
endlocal
