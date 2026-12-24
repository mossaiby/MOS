<#
.SYNOPSIS
  Write the MOS disk image to a USB stick (Windows, run as Administrator).

.DESCRIPTION
  Copies build\x86_64-debug\pc\mos.img sector by sector to a USB disk, which ERASES EVERYTHING on it.
  Only disks on the USB bus are offered; the disk number and its model must be confirmed.
  The image is hybrid (BIOS MBR + UEFI ESP), so the stick boots on both kinds of firmware.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\write-usb.ps1
  powershell -ExecutionPolicy Bypass -File scripts\write-usb.ps1 -Image build\x86_64-debug\pc\mos.img -DiskNumber 3
#>
param(
    [string]$Image = (Join-Path $PSScriptRoot "..\build\x86_64-debug\pc\mos.img"),
    [int]$DiskNumber = -1
)
$ErrorActionPreference = "Stop"

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Error "Run this script from an elevated (Administrator) PowerShell."
}
$Image = (Resolve-Path $Image).Path
$imgSize = (Get-Item $Image).Length
Write-Host ("Image: {0} ({1:N1} MiB)" -f $Image, ($imgSize / 1MB))

$usb = @(Get-Disk | Where-Object { $_.BusType -eq "USB" })
if ($usb.Count -eq 0) { Write-Error "No USB disk found. Insert the stick and try again." }
Write-Host "`nUSB disks:"
$usb | Format-Table Number, FriendlyName, @{n = "Size (GiB)"; e = { "{0:N1}" -f ($_.Size / 1GB) } }, PartitionStyle -AutoSize | Out-Host

if ($DiskNumber -lt 0) { $DiskNumber = [int](Read-Host "Disk number to OVERWRITE") }
$disk = $usb | Where-Object { $_.Number -eq $DiskNumber }
if (-not $disk) { Write-Error "Disk $DiskNumber is not a USB disk; refusing." }
if ($disk.IsBoot -or $disk.IsSystem) { Write-Error "Disk $DiskNumber holds the running system; refusing." }
if ($disk.Size -lt $imgSize) { Write-Error "Disk $DiskNumber is smaller than the image." }

Write-Host ("`nALL DATA on disk {0} '{1}' ({2:N1} GiB) will be destroyed." -f $disk.Number, $disk.FriendlyName, ($disk.Size / 1GB))
$answer = Read-Host "Type the disk's name exactly ('$($disk.FriendlyName)') to continue"
if ($answer -ne $disk.FriendlyName) { Write-Host "Cancelled."; exit 1 }

# Release Windows' hold on the stick's volumes, then write the raw image.
Clear-Disk -Number $DiskNumber -RemoveData -RemoveOEM -Confirm:$false -ErrorAction SilentlyContinue
Set-Disk -Number $DiskNumber -IsOffline $true -ErrorAction SilentlyContinue

$chunk = 1MB
$src = [System.IO.File]::OpenRead($Image)
$dst = New-Object System.IO.FileStream("\\.\PhysicalDrive$DiskNumber", [System.IO.FileMode]::Open,
    [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::ReadWrite, $chunk, [System.IO.FileOptions]::WriteThrough)
try {
    $buf = New-Object byte[] $chunk
    $done = 0
    while (($n = $src.Read($buf, 0, $chunk)) -gt 0) {
        if ($n % 512) { $n += 512 - ($n % 512); }   # whole sectors (the image is sector-sized anyway)
        $dst.Write($buf, 0, $n)
        $done += $n
        Write-Progress -Activity "Writing MOS to disk $DiskNumber" -PercentComplete ([int](100 * $done / $imgSize))
    }
    $dst.Flush()
} finally {
    $src.Close()
    $dst.Close()
}
Set-Disk -Number $DiskNumber -IsOffline $false -ErrorAction SilentlyContinue
Write-Host ("Wrote {0:N1} MiB. Eject the stick, then boot it with the firmware's boot menu (F12 on Acer)." -f ($done / 1MB))
