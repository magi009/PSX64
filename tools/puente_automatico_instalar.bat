@echo off
rem Instalar el puente automatico de PSX64 (sin administrador).
rem Con el instalado, basta con abrir "PSX64 Puente PC" en la consola: la PC se conecta sola.
cd /d "%~dp0"
if not exist puente_pc.exe (
    echo No encontre puente_pc.exe en esta carpeta.
    pause
    exit /b
)
puente_pc.exe --instalar-servicio
echo.
pause
