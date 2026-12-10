# Compila o runtime e o codigo gerado do NSMB2 para o PC (verificacao), com o MSVC x64 do VS2022 BuildTools.
#   -Gen     recompila o codigo gerado (Generated\nsmb2-eur-pc); sem ele, so o runtime e o link
#   -GenOpt  otimizacao do codigo gerado (padrao /O1, como o build de release do NSMB2 Recompiled)
# Saida: Builds\pc\nsmb2_pc.exe (pasta de dados: Builds\pc\run, ou NSMB2_DATA_DIR)
param([switch]$Gen, [string]$GenOpt = '/O1')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
$inc = Join-Path $root 'Source\runtime\include'
$genDir = Join-Path $root 'Generated\nsmb2-eur-pc'
$objGen = Join-Path $root 'Builds\obj\pc_gen'
$objRt = Join-Path $root 'Builds\obj\pc_rt'
$out = Join-Path $root 'Builds\pc'
New-Item -ItemType Directory -Force $objGen, $objRt, $out | Out-Null

function Invoke-Vc([string]$what, [string]$cmdline) {
    $bat = Join-Path $root 'Builds\obj\pc_vc.cmd'
    $installer = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer'
    $log = Join-Path $root ("Builds\obj\pc_" + ($what -replace '\W', '_') + '.log')
    Set-Content -Encoding ascii -LiteralPath $bat -Value "@echo off`r`nset `"PATH=$installer;%PATH%`"`r`ncall `"$vcvars`" >nul 2>&1`r`n$cmdline > `"$log`" 2>&1`r`nexit /b %errorlevel%"
    $t = [Diagnostics.Stopwatch]::StartNew()
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & cmd /c "`"$bat`""
    $code = $LASTEXITCODE
    $ErrorActionPreference = $old
    Get-Content -LiteralPath $log | Where-Object { $_ -match 'error|warning|fatal|LNK' } | Select-Object -First 60 |
        ForEach-Object { Write-Host $_ }
    if ($code -ne 0) { throw "$what falhou (codigo $code); log: $log" }
    Write-Host ("{0}: {1:N1} s" -f $what, $t.Elapsed.TotalSeconds)
}

if ($Gen -or -not (Test-Path (Join-Path $objGen 'lookup.obj'))) {
    Invoke-Vc 'codigo gerado' "cl /nologo /c $GenOpt /bigobj /fp:precise /w /MT /MP /DRECOMP_TRACE_RING /I`"$inc`" /I`"$genDir`" /Fo`"$objGen\\`" `"$genDir\*.c`""
}

$rt = Get-ChildItem -Recurse -File (Join-Path $root 'Source\runtime') -Filter *.cpp |
    Where-Object { $_.Name -ne 'frontend_xbox.cpp' } | ForEach-Object { "`"$($_.FullName)`"" }
Invoke-Vc 'runtime' ("cl /nologo /c /O2 /MT /EHsc /W3 /wd4996 /wd4244 /wd4267 /wd4146 /Zi /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DRECOMP_TRACE_RING /MP /I`"$inc`" /Fo`"$objRt\\`" /Fd`"$objRt\\runtime.pdb`" " + ($rt -join ' '))

$exe = Join-Path $out 'nsmb2_pc.exe'
Invoke-Vc 'link' "link /nologo /OUT:`"$exe`" /DEBUG /SUBSYSTEM:CONSOLE /STACK:16777216 `"$objRt\*.obj`" `"$objGen\*.obj`" winmm.lib"
Write-Host "pronto: $exe"
