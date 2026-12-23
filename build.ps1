# Сборка GPUTest: движок + GUI-оболочка (MSVC x64)
$ErrorActionPreference = "Stop"
$vs   = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
$root = $PSScriptRoot
$exe  = Join-Path $root "gputest.exe"
$gui  = Join-Path $root "gputest-gui.exe"
New-Item -ItemType Directory -Force -Path (Join-Path $root "build")      | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $root "build\gui")  | Out-Null

cmd /c "`"$vs`" && cl /nologo /EHsc /O2 /utf-8 /W3 `"$root\src\main.cpp`" /Fe:`"$exe`" /Fo:$root\build\ /link d3d11.lib dxgi.lib d3dcompiler.lib wbemuuid.lib ole32.lib oleaut32.lib advapi32.lib setupapi.lib comsupp.lib"
if ($LASTEXITCODE -ne 0) { throw "Ошибка компиляции движка" }
Write-Host "OK: $exe" -ForegroundColor Green

cmd /c "`"$vs`" && cl /nologo /EHsc /O2 /utf-8 /W3 `"$root\src\gui.cpp`" `"$root\src\ramtest.cpp`" /Fe:`"$gui`" /Fo:$root\build\gui\ /link user32.lib gdi32.lib dwmapi.lib ole32.lib oleaut32.lib wbemuuid.lib wevtapi.lib advapi32.lib"
if ($LASTEXITCODE -ne 0) { throw "Ошибка компиляции GUI" }
Write-Host "OK: $gui" -ForegroundColor Green