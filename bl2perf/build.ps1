# Builds build\bl2perf.suprx: config.c, bl2prof and bl2tick as release (BL2_RELEASE), perf.c around them.
$ErrorActionPreference = 'Stop'
$sdk = $env:VITASDK
if (-not $sdk) { throw 'Set the environment variable VITASDK to the folder of your VitaSDK first.' }
$bin = Join-Path $sdk 'bin'
$env:VITASDK = $sdk
$out = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force $out | Out-Null

function Invoke-Step([string]$exe, [string[]]$argv) {
    & (Join-Path $bin $exe) @argv
    if ($LASTEXITCODE -ne 0) { throw "$exe failed ($LASTEXITCODE)" }
}
# unused functions and variables: the tests, which the release leaves out
$flags = '-c', '-Wall', '-Wextra', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-but-set-variable', '-O2', '-std=gnu99', '-fno-builtin', '-DBL2_RELEASE'
$parts = @(
    @('perf', 'src\perf.c', @()),
    @('config', 'src\config.c', @()),
    @('prof', '..\bl2prof\src\main.c', @('-Dmodule_start=prof_start', '-Dmodule_stop=prof_stop')),
    @('tick', '..\bl2tick\src\main.c', @('-Dmodule_start=tick_start', '-Dmodule_stop=tick_stop'))
)
$objs = foreach ($p in $parts) {
    $obj = Join-Path $out "$($p[0]).o"
    Invoke-Step 'arm-vita-eabi-gcc.exe' ($flags + $p[2] + @((Join-Path $PSScriptRoot $p[1]), '-o', $obj)) | Out-Host
    $obj
}
$elf = Join-Path $out 'bl2perf'
Invoke-Step 'arm-vita-eabi-gcc.exe' (@('-Wl,-q', '-nostdlib') + $objs + @(
    '-ltaihen_stub', '-lSceLibKernel_stub', '-lSceKernelThreadMgr_stub', '-lSceKernelModulemgr_stub', '-lSceIofilemgr_stub',
    '-lSceCtrl_stub', '-lSceGxm_stub', '-lSceDisplay_stub', '-lSceSysmem_stub', '-lgcc', '-o', $elf))
Invoke-Step 'vita-elf-create.exe' @('-e', (Join-Path $PSScriptRoot 'exports.yml'), $elf, "$elf.velf")
Invoke-Step 'vita-make-fself.exe' @('-c', "$elf.velf", "$elf.suprx")
Write-Host "built $elf.suprx ($((Get-Item "$elf.suprx").Length) bytes)"