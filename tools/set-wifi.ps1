<#
.SYNOPSIS
  Provision Wi-Fi for a Raspberry Pi OS (Trixie / cloud-init) image on a USB stick,
  without a monitor, keyboard or Ethernet cable.

.DESCRIPTION
  Raspberry Pi OS Trixie uses cloud-init. The boot partition carries
  network-config (netplan v2) and meta-data. cloud-init only applies
  network-config on the FIRST boot, so this script also bumps instance_id
  in meta-data, which makes cloud-init treat the next boot as a new instance
  and apply the network settings again.

  Works on PowerShell 5.1 (Windows built-in).

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\set-wifi.ps1 -Ssid "MyHome" -Password "secret123"

.EXAMPLE
  # add an alias SSID in case the real one has a typo / prefix
  powershell -ExecutionPolicy Bypass -File .\set-wifi.ps1 -Ssid "@MyHome","MyHome" -Password "secret123"
#>

param(
    [Parameter(Mandatory = $true)][string[]]$Ssid,
    [Parameter(Mandatory = $true)][string]$Password,
    [string]$Country = "CN",
    [switch]$Hidden,
    [switch]$RestoreUserFiles
)

$ErrorActionPreference = "Stop"

# --- locate the boot partition (the FAT32 volume that has network-config) ---
$root = $null
foreach ($d in (Get-PSDrive -PSProvider FileSystem)) {
    if ($d.Root -and (Test-Path (Join-Path $d.Root "cmdline.txt")) -and
        (Test-Path (Join-Path $d.Root "config.txt"))) {
        $root = $d.Root
        break
    }
}
if (-not $root) {
    Write-Host "ERROR: no Raspberry Pi boot partition found." -ForegroundColor Red
    Write-Host "       plug the USB stick into this PC and make sure it shows up as a drive (E:, F:, ...)"
    exit 1
}

Write-Host "boot partition : $root"
Write-Host "SSID(s)        : $($Ssid -join ' | ')"
Write-Host "country        : $Country"

function Write-Utf8NoBom([string]$path, [string]$text) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($path, $text.Replace("`r`n", "`n"), $enc)
}

function Backup-File([string]$path) {
    if (Test-Path $path) {
        $bak = "$path.bak"
        if (-not (Test-Path $bak)) {
            Copy-Item $path $bak -Force
            Write-Host "backup         : $bak"
        }
    }
}

# --- YAML-safe escaping for double quoted scalars ---
function YamlDq([string]$s) {
    return $s.Replace("\", "\\").Replace('"', '\"')
}

$passEsc = YamlDq $Password
$apLines = ""
foreach ($s in $Ssid) {
    $apLines += "        `"$(YamlDq $s)`":`n"
    if ($Hidden) { $apLines += "          hidden: true`n" }
    $apLines += "          password: `"$passEsc`"`n"
}

$yaml = "network:`n" +
        "  version: 2`n" +
        "  wifis:`n" +
        "    wlan0:`n" +
        "      dhcp4: true`n" +
        "      optional: true`n" +
        "      regulatory-domain: $Country`n" +
        "      access-points:`n" +
        $apLines

$netPath = Join-Path $root "network-config"
Backup-File $netPath
Write-Utf8NoBom $netPath $yaml
Write-Host "written        : $netPath"

# --- force cloud-init to run the network stage again ---
$metaPath = Join-Path $root "meta-data"
if (Test-Path $metaPath) {
    Backup-File $metaPath
    $meta = [System.IO.File]::ReadAllText($metaPath)
    $newId = "rpios-image-" + (Get-Date -Format "yyyyMMddHHmmss")
    if ($meta -match '(?m)^instance_id:') {
        $meta = [regex]::Replace($meta, '(?m)^instance_id:.*$', "instance_id: $newId")
    } else {
        $meta = $meta.TrimEnd() + "`ninstance_id: $newId`n"
    }
    Write-Utf8NoBom $metaPath $meta
    Write-Host "instance_id    : $newId"
}

# --- optional safety net: re-create first-boot user files ---
if ($RestoreUserFiles) {
    $userconf = Join-Path $root "userconf.txt"
    if (-not (Test-Path $userconf)) {
        $hash = '$6$Wa6Pe1QoKexLhfjv$ZC8tH/rQpbotQBrwud4VL5BcsFKArzoRqVImny5N4N3af6omrPQ/Y1Hv0anDtdpvJrSloPBH2/ZdYqtWXeegD0'
        Write-Utf8NoBom $userconf ("pi:" + $hash)
        Write-Host "userconf.txt   : recreated (user pi / password <your-password>)"
    }
    $sshFile = Join-Path $root "ssh"
    if (-not (Test-Path $sshFile)) {
        Write-Utf8NoBom $sshFile "on"
        Write-Host "ssh file       : recreated"
    }
}

# --- show result ---
Write-Host ""
Write-Host "--- network-config ---"
Get-Content $netPath
Write-Host "----------------------"

# --- flush ---
$letter = $root.TrimEnd('\').TrimEnd(':')
try { Write-VolumeCache -DriveLetter $letter -ErrorAction Stop; Write-Host "cache flushed" }
catch { Write-Host "cache flush skipped ($($_.Exception.Message))" }

Write-Host ""
Write-Host "Done. Safely eject the drive, plug it back into the Pi, power on." -ForegroundColor Green
Write-Host "First boot takes 2-4 minutes (cloud-init re-runs)." -ForegroundColor Green
Write-Host "Then from this PC:  ssh pi@raspberrypi.local   (password: <your-password>)"
