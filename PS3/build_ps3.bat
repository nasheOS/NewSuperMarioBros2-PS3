@echo off
rem NSMB2 PS3 (SN Systems SNC, SDK oficial 4.75) - build completo sin nmake/MSBuild.
rem Uso: build_ps3.bat [clean] [probe]
rem   clean : borra build\obj y artefactos antes de compilar
rem   probe : compila solo port_probe.cpp (smoke test del SDK, ~2 s)
setlocal EnableExtensions EnableDelayedExpansion
rem CELL_SDK del entorno puede venir en formato MSYS (/C/usr/local/cell): se ignora si no existe.
set "CELL_SDK=C:\usr\local\cell"
if not exist "%CELL_SDK%\host-win32\sn\bin\ps3ppusnc.exe" if defined SCE_PS3_ROOT set "CELL_SDK=%SCE_PS3_ROOT%"
set "SCE_PS3_ROOT=%CELL_SDK%"
set "SNC=%CELL_SDK%\host-win32\sn\bin\ps3ppusnc.exe"
set "LD=%CELL_SDK%\host-win32\sn\bin\ps3ppuld.exe"
set "FSELF=%CELL_SDK%\host-win32\bin\make_fself.exe"
set "PS3DIR=%~dp0"
set "ROOT=%~dp0.."
set "BUILD=%PS3DIR%build"
set "OBJ=%BUILD%\obj"
set "INC=-I%SCE_PS3_ROOT%\target\ppu\include -I%SCE_PS3_ROOT%\target\common\include -I%ROOT%\Source\runtime -I%ROOT%\Source\runtime\core -I%ROOT%\Source\runtime\include -I%PS3DIR%Port\include -I%ROOT%\Generated\nsmb2-eur-pc"
set "DEFS=-D_PS3 -D__CELLOS_LV2__ -D__SNC__ -DSN_TARGET_PS3"
set "LIBS=%SCE_PS3_ROOT%\target\ppu\lib\libgcm_cmd.a %SCE_PS3_ROOT%\target\ppu\lib\libgcm_sys_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libsysmodule_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libaudio_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libfs_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libio_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libsysutil_stub.a %SCE_PS3_ROOT%\target\ppu\lib\libsyscall.a %SCE_PS3_ROOT%\target\ppu\lib\libc.a %SCE_PS3_ROOT%\target\ppu\lib\libm.a"

if not exist "%SNC%" (echo SDK no encontrado en %CELL_SDK% & exit /b 2)
if "%~1"=="clean" if exist "%OBJ%" rmdir /s /q "%OBJ%"
if not exist "%OBJ%" mkdir "%OBJ%"
if not exist "%BUILD%\package\USRDIR" mkdir "%BUILD%\package\USRDIR"

if "%~1"=="probe" goto :probe

echo === Runtime C++ (SNC) ===
for /F "tokens=*" %%F in (%PS3DIR%ps3_sources.txt) do (
  for %%N in ("%%F") do set "OBJNAME=%%~nN"
  if not exist "%OBJ%\!OBJNAME!.obj" (
    echo [cpp] %%F
    "%SNC%" -c -O2 %INC% %DEFS% -o "%OBJ%\!OBJNAME!.obj" "%ROOT%\%%F"
    if errorlevel 1 (echo FALLO: %%F & exit /b 1)
  )
)

echo === Entrada / proceso ===
if not exist "%OBJ%\ps3_process_param.obj" (
  "%SNC%" -c -O2 -Xc+=c99 %INC% %DEFS% -o "%OBJ%\ps3_process_param.obj" "%PS3DIR%Port\src\ps3_process_param.c"
  if errorlevel 1 exit /b 1
)

echo === Codigo generado (C, -Xc+=c99) ===
for %%F in (%ROOT%\Generated\nsmb2-eur-pc\*.c) do (
  for %%N in ("%%F") do set "OBJNAME=%%~nN"
  if not exist "%OBJ%\!OBJNAME!.obj" (
    echo [gen] !OBJNAME!.obj
    "%SNC%" -c -O2 -Xc+=c99 %INC% %DEFS% -o "%OBJ%\!OBJNAME!.obj" "%%F"
    if errorlevel 1 (echo FALLO: %%F & exit /b 1)
  )
)
goto :link

:probe
echo === Probe PS3 solo ===
"%SNC%" -c -O2 %INC% %DEFS% -o "%OBJ%\port_probe.obj" "%PS3DIR%port_probe.cpp"
if errorlevel 1 exit /b 1
if not exist "%OBJ%\ps3_process_param.obj" (
  "%SNC%" -c -O2 -Xc+=c99 %INC% %DEFS% -o "%OBJ%\ps3_process_param.obj" "%PS3DIR%Port\src\ps3_process_param.c"
  if errorlevel 1 exit /b 1
)

:link
echo === Link ELF ===
set "OBJS="
for %%F in (%OBJ%\*.obj) do set "OBJS=!OBJS! %%~nxF"
pushd "%OBJ%"
"%LD%" -o "%BUILD%\NSMB2_PS3.elf" %OBJS% %LIBS%
if errorlevel 1 (echo FALLO en link & popd & exit /b 1)
popd

echo === SELF (make_fself) ===
"%FSELF%" "%BUILD%\NSMB2_PS3.elf" "%BUILD%\EBOOT.BIN"
if errorlevel 1 exit /b 1
copy /y "%BUILD%\EBOOT.BIN" "%BUILD%\package\USRDIR\EBOOT.BIN" >nul
echo BUILD PS3 OK: %BUILD%\EBOOT.BIN
dir "%BUILD%\EBOOT.BIN"
exit /b 0
