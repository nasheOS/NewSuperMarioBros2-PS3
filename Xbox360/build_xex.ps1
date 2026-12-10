# Compila o NSMB2 para o Xbox 360 com o XDK (cl 16, link, imagexex): o codigo gerado (Generated\nsmb2-eur-x360,
# com os pragmas do xenon_postpass) e o runtime (Source\runtime). Saida: Builds\xex\default.xex.
# O codigo gerado e traduzido do cartucho do usuario: os objetos e o XEX nunca saem desta maquina sem o jogo dele.
# /GR no runtime e obrigatorio: o cl do XDK compila sem RTTI por padrao e dynamic_cast/dynamic_pointer_cast so dao
# o aviso C4541 e travam no console (KNOWN_ISSUES NSMB2-07).
#   powershell -ExecutionPolicy Bypass -File Xbox360\build_xex.ps1 [-Gen]
#   -Gen  recompila o codigo gerado (sem ele, reaproveita Builds\obj\x360_gen se existir)
param([switch]$Gen, [string[]]$GenFiles = @())
$ErrorActionPreference = 'Continue'
$X = $env:XEDK
if (-not $X) { throw 'XEDK nao definido: instale o Xbox 360 SDK' }
$env:PATH = "$X\bin\win32;$env:PATH"
$env:INCLUDE = "$X\include\xbox"
$env:LIB = "$X\lib\xbox"
$root = Split-Path -Parent $PSScriptRoot
$inc = Join-Path $root 'Source\runtime\include'
$genDir = Join-Path $root 'Generated\nsmb2-eur-x360'
$objGen = Join-Path $root 'Builds\obj\x360_gen'
$objRt = Join-Path $root 'Builds\obj\x360_rt'
$out = Join-Path $root 'Builds\xex'
New-Item -ItemType Directory -Force $objGen, $objRt, $out | Out-Null

function Invoke-Tool([string]$what, [string]$exe, [string[]]$arguments) {
    $log = Join-Path $root ("Builds\obj\x360_" + ($what -replace '\W', '_') + '.log')
    $t = [Diagnostics.Stopwatch]::StartNew()
    & $exe @arguments > $log 2>&1
    $code = $LASTEXITCODE
    $lines = Get-Content -LiteralPath $log | Where-Object { $_ -match ': (fatal )?error |LNK\d+|warning C4(700|701|703|715|716)' }
    $lines | Select-Object -First 40 | ForEach-Object { Write-Host $_ }
    Write-Host ("{0}: {1:N1} s (saida {2})" -f $what, $t.Elapsed.TotalSeconds, $code)
    if ($code -ne 0) { throw "$what falhou; log: $log" }
}

$genFlags = @('/nologo', '/c', '/O2', '/TP', '/fp:precise', '/EHs-c-', '/GF', '/Gy', '/W3', '/wd4102', '/wd4101',
              '/wd4068', '/D_XBOX', '/DNDEBUG', '/DRECOMP_TRACE_RING', "/I$inc", "/I$genDir", '/MP', "/Fo$objGen\\")
if ($Gen -or -not (Test-Path (Join-Path $objGen 'lookup.obj'))) {
    $srcs = Get-ChildItem $genDir -Filter *.c | ForEach-Object { $_.FullName }
    Invoke-Tool 'codigo gerado' 'cl' ($genFlags + $srcs)
} elseif ($GenFiles.Count) {
    # -GenFiles recomp_0011.c,...: recompila so esses arquivos do codigo gerado (ex.: depois de um gancho do postpass)
    $srcs = $GenFiles | ForEach-Object { Join-Path $genDir $_ }
    Invoke-Tool 'codigo gerado (parcial)' 'cl' ($genFlags + $srcs)
}

$rtFlags = @('/nologo', '/c', '/O2', '/TP', '/EHsc', '/GR', '/GF', '/Gy', '/Zi', '/W3', '/wd4996', '/wd4244', '/wd4267',
             '/wd4146', '/wd4100', '/wd4800', '/D_XBOX', '/DNDEBUG', '/DRECOMP_TRACE_RING', "/I$inc", '/MP', "/Fo$objRt\\", "/Fd$objRt\vc.pdb")
$rt = Get-ChildItem -Recurse -File (Join-Path $root 'Source\runtime') -Filter *.cpp |
    Where-Object { $_.Name -ne 'frontend_pc.cpp' } | ForEach-Object { $_.FullName }
Invoke-Tool 'runtime' 'cl' ($rtFlags + $rt)

$objs = @(Get-ChildItem $objRt -Filter *.obj | ForEach-Object { $_.FullName }) +
        @(Get-ChildItem $objGen -Filter *.obj | ForEach-Object { $_.FullName })
$libs = 'xapilib.lib', 'd3d9.lib', 'd3dx9.lib', 'xgraphics.lib', 'xaudio2.lib', 'x3daudio.lib', 'xmcore.lib',
        'xinput2.lib', 'xboxkrnl.lib'
Invoke-Tool 'link' 'link' (@('/nologo', '/DEBUG', '/OPT:REF', '/OPT:ICF', '/STACK:1048576', "/OUT:$out\nsmb2.exe",
                             "/PDB:$out\nsmb2.pdb") + $objs + $libs)
Invoke-Tool 'imagexex' 'imagexex' @('/nologo', "/IN:$out\nsmb2.exe", "/OUT:$out\default.xex")
Get-Item "$out\default.xex" | ForEach-Object { '{0}  {1:N1} MB' -f $_.FullName, ($_.Length / 1MB) }
