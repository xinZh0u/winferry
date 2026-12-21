# Prepare a Windows 11 x64 guest for the test-signed vgpu3d (virtio-gpu Venus) 3D driver.
# Run in an elevated PowerShell INSIDE the guest. This does NOT install vgpu3d itself.
# Current WinFerry Win10 guest is unsupported; use only with a backed-up Windows 11 VM.
$ErrorActionPreference = 'Continue'

$cv = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
$build = [int]$cv.CurrentBuild
$product = "$($cv.ProductName) build $build.$($cv.UBR)"
Write-Host "Windows: $product"
if ($build -lt 22000) {
    Write-Warning "vgpu3d requires Windows 11 x64 (build >= 22000). This guest is build $build; do not install vgpu3d here."
}

Write-Host "`n== Secure Boot / test signing"
try { $sb = Confirm-SecureBootUEFI -ErrorAction Stop; Write-Host "SecureBoot=$sb" } catch { Write-Host "SecureBoot not available/not enforced ($($_.Exception.Message))" }
bcdedit /enum '{current}' | Select-String -Pattern 'testsigning|hypervisorlaunchtype'

Write-Host "`n== Free space"
$d = Get-PSDrive C
$freeMB = [math]::Round($d.Free / 1MB)
Write-Host "C: free = $freeMB MB (need several GB for safe operation; vgpu3d package alone ~200 MB)"
if ($freeMB -lt 2048) { Write-Warning "C: free space is very low; enlarge the disk or clean safe caches first." }

Write-Host "`n== Video adapters / virtio-gpu drivers"
Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, Status | Format-Table -AutoSize
Get-ChildItem 'C:\Windows\System32\DriverStore\FileRepository' -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match 'viogpudo|vgpu3d|qxl' } | Select-Object Name | Format-Table -AutoSize

if ($build -ge 22000) {
    Write-Host "`n== Disable hibernation / Fast Startup (required by vgpu3d)"
    powercfg /hibernate off
    Write-Host "== Enable test signing (Secure Boot must not be enforced)"
    bcdedit /set testsigning on
    Write-Host "`nNext: full shutdown, change VM XML to virtio-gpu-gl + Venus (scripts/gpu-virtualization-patch-domain.py),"
    Write-Host "boot and confirm virtio-gpu adapter, then install the vgpu3d release package elevated:"
    Write-Host "  https://github.com/fastchain/vgpu3d/releases"
} else {
    Write-Host "`nNo changes to test signing/hibernation were made because this is not Windows 11."
}
