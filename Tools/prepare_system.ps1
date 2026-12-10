# Gera os dados de sistema que o NSMB2 pede ao 3DS e que nao vem no cartucho: o arquivo de Mii (0004009B00010202,
# data\mii.romfs) e a fonte compartilhada (data\shared-font.bcfnt). Mesma solucao e mesmos arquivos fixados do
# NSMB2 Recompiled (scripts/prepare_system.ps1, MIT, Okxmir): a ferramenta aberta citra_system_archives (B3n30,
# GPL-2.0, commit f470e0c9) monta pecas de Mii e uma fonte abertas, sem conteudo da Nintendo. A ferramenta so roda
# aqui para gerar os dados; nenhum codigo dela entra no runtime.
# Saida: GameData\system\mii.romfs e GameData\system\shared-font.bcfnt (locais; nao publicar junto do jogo).
# os comandos nativos (pip, python) escrevem avisos no stderr: conferir $LASTEXITCODE em vez de parar
$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'
$root = Split-Path -Parent $PSScriptRoot
$upstream = Join-Path $root 'Tools\upstream\system-archives'
$out = Join-Path $root 'GameData\system'
New-Item -ItemType Directory -Force $upstream, $out | Out-Null

function Get-Sha256([string]$path) { (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash }

$commit = 'f470e0c9d341db73b8a24880295d2eab4cd81660'
$archive = Join-Path $upstream 'system-archives-pinned.zip'
if (-not (Test-Path -LiteralPath $archive)) {
    Invoke-WebRequest -Uri "https://codeload.github.com/B3n30/citra_system_archives/zip/$commit" -OutFile $archive -TimeoutSec 120
}
if ((Get-Sha256 $archive) -ne '2F2072DE4026462E786BC0E6040238A6FDE356325041CABC4D66F9432F75E3DB') {
    throw 'SHA-256 do arquivo do citra_system_archives nao confere'
}
$wheelName = 'pypng-0.20220715.0-py3-none-any.whl'
$wheel = Join-Path $upstream $wheelName
if (-not (Test-Path -LiteralPath $wheel)) {
    & python -m pip download --no-cache-dir --no-deps --only-binary ':all:' --dest $upstream pypng==0.20220715.0
    if ($LASTEXITCODE -ne 0) { throw 'nao foi possivel baixar o pypng' }
}
if ((Get-Sha256 $wheel) -ne '4A43E969B8F5AAAFB2A415536C1A8EC7E341CD6A3F957FD5B5F32A4CFEED902C') {
    throw 'SHA-256 do pypng nao confere'
}
$source = Join-Path $upstream "citra_system_archives-$commit"
if (-not (Test-Path -LiteralPath $source)) { Expand-Archive -LiteralPath $archive -DestinationPath $upstream -Force }

$scratch = Join-Path $upstream 'tmp'
New-Item -ItemType Directory -Force $scratch | Out-Null
$saved = @{ PYTHONPATH = $env:PYTHONPATH; TEMP = $env:TEMP; TMP = $env:TMP }
Push-Location -LiteralPath (Join-Path $source 'shared_font')
try {
    $env:TEMP = $scratch
    $env:TMP = $scratch
    $env:PYTHONPATH = "$source;$wheel"
    & python -c "import PIL"
    if ($LASTEXITCODE -ne 0) { throw 'o Pillow nao esta instalado no Python' }
    & python (Join-Path $source 'mii\mii.py') -c (Join-Path $source 'mii\custom') (Join-Path $out 'mii.romfs')
    if ($LASTEXITCODE -ne 0) { throw 'falhou a geracao do arquivo de Mii' }
    & python create_png.py
    if ($LASTEXITCODE -ne 0) { throw 'falhou a geracao dos glifos da fonte' }
    Copy-Item -Path 'reserved_unicode_chars\*.png' -Destination '.'
    & python bcfnt.py -c -y -f code.bcfnt
    if ($LASTEXITCODE -ne 0) { throw 'falhou a geracao do BCFNT' }
    Copy-Item -LiteralPath 'code.bcfnt' -Destination (Join-Path $out 'shared-font.bcfnt') -Force
} finally {
    $env:PYTHONPATH = $saved.PYTHONPATH
    $env:TEMP = $saved.TEMP
    $env:TMP = $saved.TMP
    Pop-Location
}
Get-ChildItem $out | ForEach-Object { '{0}  {1} bytes  SHA-256 {2}' -f $_.Name, $_.Length, (Get-Sha256 $_.FullName) }

