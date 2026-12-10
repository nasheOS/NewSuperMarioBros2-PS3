@echo off
setlocal
set "CELL_SDK=C:\usr\local\cell"
echo Checking SN Systems PS3 SDK 4.75 at %CELL_SDK%
for %%F in ("%CELL_SDK%\host-win32\sn\bin\ps3ppusnc.exe" "%CELL_SDK%\host-win32\sn\bin\ps3ppuld.exe" "%CELL_SDK%\host-win32\bin\make_fself.exe" "%CELL_SDK%\target\ppu\include" "%CELL_SDK%\samples\mk\sdk.makedef-snc.mk") do (
  if not exist %%F (
    echo MISSING: %%~F
    set "FAILED=1"
  ) else (
    echo FOUND: %%~F
  )
)
"%CELL_SDK%\host-win32\sn\bin\ps3ppusnc.exe" -version
rem ps3ppusnc -version imprime uso y sale con codigo 1: encontrado = OK
if defined FAILED (
  echo SDK layout differs from the expected SN 4.75 layout. Check the paths above.
  exit /b 2
)
echo SDK SN 4.75 OK (%SCE_PS3_ROOT%)
exit /b 0
