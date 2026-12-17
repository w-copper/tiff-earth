@echo off
setlocal
cd /d "%~dp0"

if exist "target\release\tiff-earth.exe" (
  if not exist "target\release\gdal-dist\gdal.dll" (
    if exist "gdal-dist\gdal.dll" (
      robocopy "gdal-dist" "target\release\gdal-dist" /E >nul
    )
  )
  if exist "target\release\gdal-dist\gdal.dll" (
    start "" "target\release\tiff-earth.exe"
    exit /b 0
  )
)

if exist "%USERPROFILE%\.cargo\bin\cargo.exe" (
  set "PATH=%USERPROFILE%\.cargo\bin;%PATH%"
) else (
  echo [TiffEarth] Rust Cargo was not found. Install Rust from https://rustup.rs/
  pause
  exit /b 1
)

if not exist "node_modules" (
  echo [TiffEarth] First run: installing Tauri CLI...
  call npm install
)
if not exist "gdal-dist\gdal.dll" (
  echo [TiffEarth] gdal-dist missing. Run:
  echo   powershell -ExecutionPolicy Bypass -File scripts\collect-gdal-dist.ps1 -CondaLib ^<GDAL install dir^>
  pause
  exit /b 1
)
if not exist "binaries\tiff-earth-tiles-x86_64-pc-windows-msvc.exe" (
  echo [TiffEarth] Building native tile server...
  call npm run native:configure
  call npm run native
  copy /y "native\build\Release\tiff-earth-tiles.exe" "binaries\tiff-earth-tiles-x86_64-pc-windows-msvc.exe" >nul
)
call npm run build
if errorlevel 1 (
  pause
  exit /b 1
)
start "" "target\release\tiff-earth.exe"
exit /b 0
