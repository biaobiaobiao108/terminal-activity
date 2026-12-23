param([string]$InstallDir = "$HOME\local\bin")
$ErrorActionPreference = 'Stop'
if (!$env:VCPKG_ROOT) { throw 'Set VCPKG_ROOT to the vcpkg installation directory.' }
$build = Join-Path $PSScriptRoot 'build/windows'
cmake -S $PSScriptRoot -B $build -A x64 "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
if ($LASTEXITCODE) { throw 'CMake configuration failed.' }
cmake --build $build --config Release --parallel
if ($LASTEXITCODE) { throw 'Build failed.' }
ctest --test-dir $build -C Release --output-on-failure
if ($LASTEXITCODE) { throw 'Tests failed.' }
New-Item -Type Directory -Force -Path $InstallDir | Out-Null
$tmp = Join-Path $InstallDir ".kpop.tmp.$PID.exe"
Copy-Item -LiteralPath "$build/Release/kpop.exe" -Destination $tmp
Move-Item -Force $tmp (Join-Path $InstallDir "kpop.exe")
Write-Output "Installed $InstallDir\kpop.exe"
