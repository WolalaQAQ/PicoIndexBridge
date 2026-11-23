@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b %errorlevel%

set "SCRIPT_DIR=%~dp0"
set "BUILD_DIR=%SCRIPT_DIR%build"
if not "%~1"=="" set "BUILD_DIR=%~f1"
set "CMAKE_BIN=%USERPROFILE%\.cache\pico-android\sdk\cmake\3.22.1\bin\cmake.exe"
set "NINJA_BIN=%USERPROFILE%\.cache\pico-android\sdk\cmake\3.22.1\bin\ninja.exe"
set "VCPKG_ROOT=%USERPROFILE%\.cache\openhouse-vcpkg"
set "OPENHOUSE_DIR=%USERPROFILE%\Documents\openhouse"

echo === Configuring PicoIndexBridge PC (MSVC x64 + OpenHouse liblh + WinRT BLE) ===
"%CMAKE_BIN%" -S "%SCRIPT_DIR%." -B "%BUILD_DIR%" -G Ninja ^
  -DCMAKE_MAKE_PROGRAM="%NINJA_BIN%" ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-avx2 ^
  -DVCPKG_OVERLAY_TRIPLETS="%OPENHOUSE_DIR%\triplets" ^
  -DPIB_OPENHOUSE_DIR="%OPENHOUSE_DIR%"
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
