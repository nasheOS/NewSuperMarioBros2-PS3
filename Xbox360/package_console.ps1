# Monta a pasta do console na estrutura definitiva do port:
#   <destino>\NSMB2X360\default.xex
#   <destino>\NSMB2X360\data\NSMB2-EUR.cxi         (jogo: particao conferida do .3ds do usuario)
#   <destino>\NSMB2X360\data\mii.romfs             (arquivo de Mii gerado por Tools\prepare_system.ps1)
#   <destino>\NSMB2X360\data\shared-font.bcfnt     (fonte compartilhada gerada por Tools\prepare_system.ps1)
#   <destino>\NSMB2X360\data\dlc\NSMB2-EUR-DLC.cia  (DLC do Coin Rush do usuario, em claro: Tools\dlc_decrypt.py)
# Com -Release grava em Builds\releases\<data>_<rotulo> (nunca sobrescreve), com LEIA-ME, nota da versao e os
# arquivos proprios somente leitura. Sem -Release grava em Builds\stage (pasta de teste no Xenia).
# A pasta contem dados do jogo do usuario: nunca distribuir.
#   powershell -ExecutionPolicy Bypass -File Xbox360\package_console.ps1 [-Release -Label teste02_jogo]
param([switch]$Release, [string]$Label = 'teste', [string]$Xex = 'Builds\xex\default.xex',
      [string]$Guide = 'Xbox360\LEIA-ME_TESTE02.txt',
      [string]$ShaderCache = 'Builds\stage\NSMB2X360\shadercache')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$cxi = Join-Path $root 'GameData\NSMB2-EUR\NSMB2-EUR.cxi'
$cia = Join-Path $root 'GameData\NSMB2-EUR-DLC\NSMB2-EUR-DLC.cia'  # gerado por: python -I Tools\dlc_decrypt.py
$mii = Join-Path $root 'GameData\system\mii.romfs'
$font = Join-Path $root 'GameData\system\shared-font.bcfnt'
$xexPath = Join-Path $root $Xex
foreach ($f in @($cxi, $xexPath, $mii, $font)) { if (-not (Test-Path -LiteralPath $f)) { throw "faltando: $f" } }
# a DLC e opcional: sem ela o Coin Rush mostra so os 3 conjuntos do jogo
$hasDlc = Test-Path -LiteralPath $cia
if (-not $hasDlc) { Write-Host "sem a DLC ($cia): o pacote vai sem ela" }
if ($Release) {
    $dest = Join-Path $root ("Builds\releases\{0}_{1}" -f (Get-Date -Format 'yyyy-MM-dd'), $Label)
    if (Test-Path -LiteralPath $dest) { throw "a release ja existe (nunca sobrescrever): $dest" }
} else {
    $dest = Join-Path $root 'Builds\stage'
}
$game = Join-Path $dest 'NSMB2X360'
New-Item -ItemType Directory -Force (Join-Path $game 'data\dlc') | Out-Null
Copy-Item -LiteralPath $xexPath -Destination (Join-Path $game 'default.xex') -Force
$link = Join-Path $game 'data\NSMB2-EUR.cxi'
if (-not (Test-Path -LiteralPath $link)) {
    try { New-Item -ItemType HardLink -Path $link -Target $cxi | Out-Null }
    catch { Copy-Item -LiteralPath $cxi -Destination $link }
}
foreach ($pair in @(@($mii, 'data\mii.romfs'), @($font, 'data\shared-font.bcfnt'))) {
    $target = Join-Path $game $pair[1]
    Copy-Item -LiteralPath $pair[0] -Destination $target -Force
}
$dlc = Join-Path $game 'data\dlc\NSMB2-EUR-DLC.cia'
if ($hasDlc -and (-not (Test-Path -LiteralPath $dlc) -or (Get-FileHash -LiteralPath $dlc).Hash -ne (Get-FileHash -LiteralPath $cia).Hash)) {
    Copy-Item -LiteralPath $cia -Destination $dlc -Force
}
# Teste 14: cache de shaders do Xbox ja compilados (gerado pelo XEX no Xenia); o console completa e grava o resto
$cacheSrc = Join-Path $root $ShaderCache
$cacheCount = 0
if ($Release -and (Test-Path -LiteralPath $cacheSrc)) {
    $cacheDst = Join-Path $game 'shadercache'
    New-Item -ItemType Directory -Force $cacheDst | Out-Null
    Copy-Item -Path (Join-Path $cacheSrc '*.bin') -Destination $cacheDst
    $cacheCount = (Get-ChildItem -LiteralPath $cacheDst -File).Count
}
if ($Release) {
    Copy-Item -LiteralPath (Join-Path $root $Guide) -Destination (Join-Path $dest 'LEIA-ME_TESTE.txt')
    $lines = @("Release $Label - montada em $(Get-Date -Format 'yyyy-MM-dd HH:mm')", '')
    foreach ($f in @('default.xex', 'data\NSMB2-EUR.cxi', 'data\mii.romfs', 'data\shared-font.bcfnt',
                     'data\dlc\NSMB2-EUR-DLC.cia')) {
        $p = Join-Path $game $f
        if (-not (Test-Path -LiteralPath $p)) { continue }
        $lines += ('{0}  {1,11} bytes  NSMB2X360\{2}' -f (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash,
                   (Get-Item -LiteralPath $p).Length, $f)
    }
    if ($cacheCount) { $lines += ('', "NSMB2X360\shadercache: $cacheCount shaders ja compilados (a pasta continua gravavel)") }
    $lines | Out-File -Encoding utf8 (Join-Path $dest 'NOTA_VERSAO.txt')
    foreach ($f in @((Join-Path $game 'default.xex'), $dlc, (Join-Path $game 'data\mii.romfs'),
                     (Join-Path $game 'data\shared-font.bcfnt'), (Join-Path $dest 'LEIA-ME_TESTE.txt'),
                     (Join-Path $dest 'NOTA_VERSAO.txt'))) { if (Test-Path -LiteralPath $f) { Set-ItemProperty -LiteralPath $f -Name IsReadOnly -Value $true } }
    Get-Content (Join-Path $dest 'NOTA_VERSAO.txt')
}
Get-ChildItem -LiteralPath $game -Recurse -File | Select-Object @{n='Arquivo';e={$_.FullName.Substring($dest.Length + 1)}}, Length
