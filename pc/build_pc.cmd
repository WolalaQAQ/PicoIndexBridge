@echo off
setlocal
set "SAVED_VCPKG_ROOT=%VCPKG_ROOT%"
if defined PIB_VCPKG_ROOT set "SAVED_VCPKG_ROOT=%PIB_VCPKG_ROOT%"
if defined VSCMD_VER goto compiler_ready
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_INSTALL=%%i"
if not defined VS_INSTALL exit /b 1
call "%VS_INSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b %errorlevel%
:compiler_ready
if defined SAVED_VCPKG_ROOT set "VCPKG_ROOT=%SAVED_VCPKG_ROOT%"

set "SCRIPT_DIR=%~dp0"
set "BUILD_DIR=%SCRIPT_DIR%build"
if not "%~1"=="" set "BUILD_DIR=%~f1"
set "CMAKE_BIN=%USERPROFILE%\.cache\pico-android\sdk\cmake\3.22.1\bin\cmake.exe"
set "NINJA_BIN=%USERPROFILE%\.cache\pico-android\sdk\cmake\3.22.1\bin\ninja.exe"
if not exist "%CMAKE_BIN%" set "CMAKE_BIN=cmake"
if not exist "%NINJA_BIN%" set "NINJA_BIN=ninja"
if not defined VCPKG_ROOT set "VCPKG_ROOT=%USERPROFILE%\.cache\openhouse-vcpkg"
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
  echo [ERR] vcpkg not found at "%VCPKG_ROOT%".
  echo       Set VCPKG_ROOT or PIB_VCPKG_ROOT to a bootstrapped vcpkg checkout.
  exit /b 1
)
if defined PIB_OPENHOUSE_DIR (
  set "OPENHOUSE_DIR=%PIB_OPENHOUSE_DIR%"
) else if not defined OPENHOUSE_DIR (
  for %%I in ("%SCRIPT_DIR%..\third_party\openhouse") do set "OPENHOUSE_DIR=%%~fI"
)
if not exist "%OPENHOUSE_DIR%\CMakeLists.txt" (
  echo [ERR] OpenHouse submodule/checkout not found at "%OPENHOUSE_DIR%".
  echo       Run: git submodule update --init third_party/openhouse
  echo       Or set PIB_OPENHOUSE_DIR / OPENHOUSE_DIR to an existing openhouse checkout.
  exit /b 1
)

rem Ensure the pinned vcpkg manifest baseline exists in shallow VCPKG_ROOT checkouts.
for /f "usebackq delims=" %%B in (`powershell -NoProfile -Command "(Get-Content -LiteralPath '%SCRIPT_DIR%vcpkg.json' -Raw | ConvertFrom-Json).'builtin-baseline'"`) do set "MANIFEST_BASELINE=%%B"
if defined MANIFEST_BASELINE (
  git -C "%VCPKG_ROOT%" cat-file -t %MANIFEST_BASELINE% >nul 2>nul
  if errorlevel 1 (
    echo === Fetching pinned vcpkg baseline %MANIFEST_BASELINE% into "%VCPKG_ROOT%" ===
    git -C "%VCPKG_ROOT%" fetch --depth 1 origin %MANIFEST_BASELINE%
    if errorlevel 1 (
      echo [ERR] Failed to fetch vcpkg baseline %MANIFEST_BASELINE%.
      echo       Update VCPKG_ROOT or check network connectivity.
      exit /b 1
    )
  )
)

set "OPENVR_ARG="
if defined PIB_OPENVR_DIR set "OPENVR_ARG=-DPIB_OPENVR_DIR=%PIB_OPENVR_DIR%"

echo === Configuring PicoIndexBridge PC (MSVC x64 + vcpkg manifest + OpenHouse liblh + WinRT BLE) ===
if defined OPENVR_ARG (
  "%CMAKE_BIN%" -S "%SCRIPT_DIR%." -B "%BUILD_DIR%" -G Ninja ^
    -DCMAKE_MAKE_PROGRAM="%NINJA_BIN%" ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
    -DVCPKG_MANIFEST_MODE=ON ^
    -DVCPKG_TARGET_TRIPLET=x64-windows-static-avx2 ^
    -DVCPKG_OVERLAY_TRIPLETS="%OPENHOUSE_DIR%\triplets" ^
    -DPIB_OPENHOUSE_DIR="%OPENHOUSE_DIR%" ^
    "%OPENVR_ARG%"
) else (
  "%CMAKE_BIN%" -S "%SCRIPT_DIR%." -B "%BUILD_DIR%" -G Ninja ^
    -DCMAKE_MAKE_PROGRAM="%NINJA_BIN%" ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
    -DVCPKG_MANIFEST_MODE=ON ^
    -DVCPKG_TARGET_TRIPLET=x64-windows-static-avx2 ^
    -DVCPKG_OVERLAY_TRIPLETS="%OPENHOUSE_DIR%\triplets" ^
    -DPIB_OPENHOUSE_DIR="%OPENHOUSE_DIR%"
)
if errorlevel 1 exit /b %errorlevel%

echo === Building pib_daemon and pib_tests ===
"%CMAKE_BIN%" --build "%BUILD_DIR%" --parallel 16
if errorlevel 1 exit /b %errorlevel%

echo === Running pib_tests ===
pushd "%BUILD_DIR%"
pib_tests.exe
set "TEST_RESULT=%errorlevel%"
popd
exit /b %TEST_RESULT%
