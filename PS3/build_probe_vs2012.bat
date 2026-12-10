@echo off
rem Smoke test historico: ahora delega en build_ps3.bat probe (sin nmake).
call "%~dp0build_ps3.bat" probe
exit /b %errorlevel%
