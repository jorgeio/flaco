@echo off
cd /d "%~dp0"
if "%~1"=="" (
  echo Drag a folder of lossless music onto this file, or run:
  echo     run.bat "D:\Music\Some folder"
  echo.
  pause
  exit /b 1
)
bench.exe %*
echo.
pause
