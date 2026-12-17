@echo off
rem NSMB2 PS3 - EBOOT NPDRM FREE (boot.bat generico adaptado para este juego)
rem Deja el ELF mas nuevo como eboot.elf en esta carpeta y ejecuta boot.bat
setlocal
cd /d "%~dp0"
scetool.exe --verbose --sce-type=SELF --compress-data=TRUE --skip-sections=FALSE --key-revision=01 --self-auth-id=1010000001000003 --self-vendor-id=01000002 --self-type=NPDRM --self-app-version=0001000000000000 --self-fw-version=0002004200000000 --self-add-shdrs=TRUE --np-license-type FREE --self-ctrl-flags=0000000000000000000000000000000000000000000000000000000000000000 --self-cap-flags=00000000000000000000000000000000000000000000003B0000000100040000 --np-app-type=EXEC --np-content-id=UP0002-NPEB90002_00-NSMB2PS3PORT0001 --np-klicensee=00000000000000000000000000000000 --np-real-fname=EBOOT.BIN --np-add-sig=FALSE --encrypt eboot.elf EBOOT.BIN
