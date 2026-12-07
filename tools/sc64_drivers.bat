@echo off
rem ======================================================================
rem  sc64_drivers.bat - Drivers del SummerCart64 en Windows (menu)
rem  Parte de PSX64. Necesita permisos de administrador (los pide solo).
rem  El menu esta escrito en PowerShell al final de este mismo archivo.
rem ======================================================================
net session >nul 2>&1
if errorlevel 1 (
    echo Pidiendo permisos de administrador...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$t = (Get-Content -LiteralPath '%~f0' -Raw -Encoding UTF8) -split ('#'+'#POWERSHELL'+'#'+'#'); Invoke-Expression $t[-1]"
exit /b

##POWERSHELL##
$ErrorActionPreference = 'Continue'
$Host.UI.RawUI.WindowTitle = 'SummerCart64 - drivers (PSX64)'
$PATRON = 'VID_0403(&|\+)PID_6014'   # chip USB del SummerCart64 (FTDI FT232H)
$PAGINA_FTDI = 'https://ftdichip.com/drivers/vcp-drivers/'

function Pausa { Write-Host ''; Read-Host 'Pulsa Enter para volver al menu' | Out-Null }

function Confirmar($texto) {
    $r = Read-Host "$texto (S/N)"
    return ($r -match '^[sS]')
}

function Dispositivos-SC64([switch]$SoloConectados) {
    if ($SoloConectados) { $d = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue }
    else { $d = Get-PnpDevice -ErrorAction SilentlyContinue }
    return @($d | Where-Object { $_.InstanceId -match $PATRON })
}

function Inf-FTDI {
    # Paquetes de driver FTDI instalados (oemNN.inf), sin depender del idioma de Windows
    $lista = @()
    Get-ChildItem -Path "$env:windir\INF" -Filter 'oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
        $txt = Get-Content -LiteralPath $_.FullName -Raw -ErrorAction SilentlyContinue
        if ($txt -and ($txt -match '(?i)ftdibus|ftdiport|ftser2k') -and ($txt -match '(?i)FTDI')) {
            $lista += $_.Name
        }
    }
    return $lista
}

function Ver-Estado {
    Write-Host ''
    Write-Host '--- SummerCart64 conectado ---' -ForegroundColor Cyan
    $con = Dispositivos-SC64 -SoloConectados
    if ($con.Count -eq 0) {
        Write-Host 'No se ve ningun SummerCart64 conectado.'
        Write-Host '  - Conecta el cartucho al PC con un cable USB de DATOS.'
        Write-Host '  - La consola puede estar apagada o encendida; el cartucho necesita estar en ella.'
    } else {
        foreach ($d in $con) {
            $estado = if ($d.Status -eq 'OK') { 'FUNCIONA' } else { "PROBLEMA ($($d.Status))" }
            Write-Host ("  {0,-12} {1,-22} {2}" -f $estado, $d.Class, $d.FriendlyName)
        }
        if ($con | Where-Object { $_.Status -ne 'OK' }) {
            Write-Host ''
            Write-Host 'Hay un dispositivo con problema: casi siempre falta el driver FTDI (opcion 2).' -ForegroundColor Yellow
        }
    }
    Write-Host ''
    Write-Host '--- Puertos COM ---' -ForegroundColor Cyan
    $puertos = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '\(COM\d+\)' }
    $hay = $false
    foreach ($p in $puertos) {
        $marca = if ($p.PNPDeviceID -match $PATRON) { '  <-- SummerCart64' } else { '' }
        Write-Host "  $($p.Name)$marca"
        $hay = $true
    }
    if (-not $hay) { Write-Host '  (ningun puerto COM)' }
    Write-Host ''
    Write-Host '--- Drivers FTDI instalados ---' -ForegroundColor Cyan
    $infs = Inf-FTDI
    if ($infs.Count -eq 0) { Write-Host '  (ninguno)' } else { $infs | ForEach-Object { Write-Host "  $_" } }
}

function Instalar-Driver {
    Write-Host ''
    Write-Host 'Buscando el instalador oficial en la web de FTDI...' -ForegroundColor Cyan
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $html = (Invoke-WebRequest -Uri $PAGINA_FTDI -UseBasicParsing -TimeoutSec 30).Content
        $m = [regex]::Matches($html, 'href="([^"]+_Setup\.(?:zip|exe))"', 'IgnoreCase')
        if ($m.Count -eq 0) { throw 'No encontre el enlace "setup executable" en la pagina.' }
        $url = $m[0].Groups[1].Value
        if ($url -notmatch '^https?:') { $url = 'https://ftdichip.com' + $url }
        $dir = Join-Path $env:TEMP 'psx64_ftdi'
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $archivo = Join-Path $dir ([IO.Path]::GetFileName($url))
        Write-Host "Descargando $url"
        Invoke-WebRequest -Uri $url -OutFile $archivo -UseBasicParsing -TimeoutSec 120
        $exe = $archivo
        if ($archivo -match '\.zip$') {
            Expand-Archive -LiteralPath $archivo -DestinationPath $dir -Force
            $exe = (Get-ChildItem -Path $dir -Recurse -Filter '*Setup*.exe' | Select-Object -First 1).FullName
            if (-not $exe) { throw 'El zip no trae el instalador.' }
        }
        $firma = Get-AuthenticodeSignature -FilePath $exe
        if ($firma.Status -ne 'Valid' -or $firma.SignerCertificate.Subject -notmatch 'Future Technology Devices') {
            throw "El instalador no tiene la firma valida de FTDI ($($firma.Status)). No lo ejecuto."
        }
        Write-Host 'Firma de FTDI verificada. Abriendo el instalador: acepta los pasos que te pida.' -ForegroundColor Green
        Start-Process -FilePath $exe -Wait
        Write-Host ''
        Write-Host 'Listo. Desconecta y vuelve a conectar el cable USB del SummerCart64,' -ForegroundColor Green
        Write-Host 'y usa la opcion 1 para comprobar que aparece su puerto COM.' -ForegroundColor Green
    } catch {
        Write-Host ''
        Write-Host "No se pudo instalar automaticamente: $($_.Exception.Message)" -ForegroundColor Yellow
        Write-Host 'Abro la pagina de FTDI: descarga "setup executable" (columna Comments) de la fila Windows Desktop.'
        Start-Process $PAGINA_FTDI
    }
}

function Ajustar-Latencia {
    Write-Host ''
    $raiz = 'HKLM:\SYSTEM\CurrentControlSet\Enum\FTDIBUS'
    $claves = @(Get-ChildItem -Path $raiz -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match 'VID_0403\+PID_6014' })
    if ($claves.Count -eq 0) {
        Write-Host 'No hay ningun SummerCart64 registrado con el driver FTDI (instala el driver primero).' -ForegroundColor Yellow
        return
    }
    foreach ($k in $claves) {
        $param = Join-Path $k.PSPath '0000\Device Parameters'
        if (Test-Path $param) {
            Set-ItemProperty -Path $param -Name 'LatencyTimer' -Value 1 -Type DWord
            Write-Host "Latencia = 1 ms en $($k.PSChildName)" -ForegroundColor Green
        }
    }
    Write-Host 'Desconecta y vuelve a conectar el cable USB para que se aplique.'
}

function Quitar-Dispositivo {
    Write-Host ''
    $todos = Dispositivos-SC64
    if ($todos.Count -eq 0) { Write-Host 'Windows no tiene registrado ningun SummerCart64.'; return }
    Write-Host 'Se quitaran estas entradas del SummerCart64 (los drivers NO se borran):'
    $todos | ForEach-Object { Write-Host "  $($_.FriendlyName)  [$($_.InstanceId)]" }
    Write-Host 'Nota: cualquier otro aparato con el mismo chip FTDI FT232H tambien aparece aqui.'
    if (-not (Confirmar 'Quitar')) { return }
    foreach ($d in $todos) { pnputil /remove-device "$($d.InstanceId)" | Out-Host }
    Write-Host 'Hecho. Al reconectar el cartucho, Windows lo detecta de nuevo.' -ForegroundColor Green
}

function Desinstalar-Drivers {
    Write-Host ''
    $infs = Inf-FTDI
    if ($infs.Count -eq 0) { Write-Host 'No hay drivers FTDI instalados.'; return }
    Write-Host 'Paquetes de driver FTDI encontrados:'
    $infs | ForEach-Object { Write-Host "  $_" }
    Write-Host ''
    Write-Host 'ATENCION: estos drivers los usan TODOS los aparatos con chip FTDI (adaptadores' -ForegroundColor Yellow
    Write-Host 'USB-serie, algunas placas y programadores), no solo el SummerCart64.' -ForegroundColor Yellow
    Write-Host 'Desconecta el cable USB del SummerCart64 antes de seguir.'
    if (-not (Confirmar 'Desinstalar estos drivers')) { return }
    foreach ($inf in $infs) { pnputil /delete-driver $inf /uninstall /force | Out-Host }
    Write-Host 'Hecho. Si quedan entradas del SummerCart64, usa tambien la opcion 4.' -ForegroundColor Green
}

function Puente-Auto([string]$bat) {
    $f = Join-Path (Get-Location) $bat
    if (-not (Test-Path $f)) {
        Write-Host "No encontre $bat en esta carpeta (viene junto a puente_pc.exe)." -ForegroundColor Yellow
        return
    }
    # explorer lo abre SIN administrador: el arranque automatico es de tu usuario
    Start-Process -FilePath 'explorer.exe' -ArgumentList "`"$f`""
    Write-Host "Abierto $bat en otra ventana." -ForegroundColor Green
}

function Abrir-Puente {
    $exe = Join-Path (Get-Location) 'puente_pc.exe'
    if (Test-Path $exe) { Start-Process -FilePath 'cmd.exe' -ArgumentList '/k', "`"$exe`"" }
    else { Write-Host 'No encontre puente_pc.exe en esta carpeta (pon el .bat junto a el).' -ForegroundColor Yellow }
}

while ($true) {
    Clear-Host
    Write-Host '============================================' -ForegroundColor Cyan
    Write-Host '   SummerCart64 - drivers en Windows (PSX64)' -ForegroundColor Cyan
    Write-Host '============================================' -ForegroundColor Cyan
    Write-Host ''
    Write-Host '  1. Ver estado (cartucho, puerto COM y drivers)'
    Write-Host '  2. Instalar driver FTDI (descarga oficial)'
    Write-Host '  3. Ajustar latencia a 1 ms (mando mas rapido en el puente)'
    Write-Host '  4. Quitar solo el SummerCart64 de Windows (conserva los drivers)'
    Write-Host '  5. Desinstalar los drivers FTDI'
    Write-Host '  6. Abrir el Administrador de dispositivos'
    Write-Host '  7. Ejecutar puente_pc.exe'
    Write-Host '  8. Puente automatico: arranca solo con Windows y se conecta al abrir el puente en la consola'
    Write-Host '  9. Quitar el puente automatico'
    Write-Host '  0. Salir'
    Write-Host ''
    $op = Read-Host 'Elige una opcion'
    switch ($op) {
        '1' { Ver-Estado; Pausa }
        '2' { Instalar-Driver; Pausa }
        '3' { Ajustar-Latencia; Pausa }
        '4' { Quitar-Dispositivo; Pausa }
        '5' { Desinstalar-Drivers; Pausa }
        '6' { Start-Process 'devmgmt.msc' }
        '7' { Abrir-Puente }
        '8' { Puente-Auto 'puente_automatico_instalar.bat' }
        '9' { Puente-Auto 'puente_automatico_quitar.bat' }
        '0' { exit }
        default { }
    }
}
