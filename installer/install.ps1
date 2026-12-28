<#
Installs the GUD USB display driver and GudPhone.exe, the program for phones, which then starts with Windows.

The driver has no Microsoft signature. This script therefore creates a certificate that exists only on this PC, signs the
driver catalogs with it, makes Windows trust it, and deletes the private key right away, so nothing else can be signed.
uninstall.ps1 removes the driver and the certificate.

  -Force  install even if a check says that it will probably not work
  -Pause  wait for Enter at the end (used by install.cmd)
#>
param([switch]$Force, [switch]$Pause)
$ErrorActionPreference = 'Stop'
$subject = 'CN=GUD USB Display (self-signed on this PC)'
$catalogs = 'gudusbdisplay.cat', 'gudphone.cat'
$files = @('GudUsbDisplay.dll', 'GudUsbDisplay.inf', 'GudPhone.inf', 'GudPhone.exe') + $catalogs
$programDir = Join-Path $env:ProgramFiles 'GudUsbDisplay'
$logDir = Join-Path $env:ProgramData 'GudUsbDisplay'
# In the source tree the driver is in out\package after build.ps1, in the ZIP file it is next to this script
$source = $PSScriptRoot
$built = Join-Path $PSScriptRoot '..\out\package'
if (-not (Test-Path (Join-Path $source 'GudUsbDisplay.dll')) -and (Test-Path (Join-Path $built 'GudUsbDisplay.dll'))) { $source = (Resolve-Path $built).Path }

function Test-Admin {
    ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Stop-Unless([bool]$Ok, [string]$Message) {
    if ($Ok) { return }
    if ($Force) { Write-Warning "$Message Continuing because of -Force."; return }
    throw "$Message Use install.ps1 -Force to try anyway."
}

function Remove-Certificates([string]$Except) {
    foreach ($store in 'My', 'CA', 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object { $_.Subject -eq $subject -and $_.Thumbprint -ne $Except } | ForEach-Object {
            if ($_.HasPrivateKey) { Remove-Item $_.PSPath -DeleteKey } else { Remove-Item $_.PSPath }
        }
    }
}

if (-not (Test-Admin)) {
    $arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    if ($Force) { $arguments += ' -Force' }
    if ($Pause) { $arguments += ' -Pause' }
    try { $process = Start-Process powershell.exe $arguments -Verb RunAs -Wait -PassThru }
    catch { Write-Host 'Administrator rights are required.' -ForegroundColor Red; exit 1 }
    # Started from here, because it must not have administrator rights
    if ($process.ExitCode -eq 0) { Start-Process (Join-Path $programDir 'GudPhone.exe') }
    exit $process.ExitCode
}

$stage = $null
$cert = $null
$installed = $false
$exitCode = 0
try {
    Write-Host '1/4 Checking this PC'
    foreach ($file in $files) {
        if (-not (Test-Path (Join-Path $source $file))) { throw "$file is missing. Extract the whole ZIP file first, then start install.cmd again. In the source tree run build.ps1 first." }
    }
    if (-not [Environment]::Is64BitProcess) { throw 'Start this script with the 64-bit PowerShell.' }
    $arch = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').PROCESSOR_ARCHITECTURE
    if ($arch -ne 'AMD64') { throw "This package is for x64 PCs, this PC is $arch." }
    $build = [int](Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuildNumber
    if ($build -lt 18362) { throw "Windows 10 version 1903 (build 18362) or later is required, this is build $build." }
    $policy = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy' -ErrorAction SilentlyContinue
    Stop-Unless ($policy.VerifiedAndReputablePolicyState -ne 1) 'Smart App Control is on and will probably block this self-signed driver.'

    Write-Host '2/4 Signing the driver for this PC'
    $stage = Join-Path $env:SystemRoot "Temp\GudUsbDisplay-$([Guid]::NewGuid())"
    New-Item -ItemType Directory $stage | Out-Null
    foreach ($file in $files) { Copy-Item (Join-Path $source $file) $stage; Unblock-File (Join-Path $stage $file) }
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(10)
    foreach ($name in 'Root', 'TrustedPublisher') {
        $store = New-Object Security.Cryptography.X509Certificates.X509Store($name, 'LocalMachine')
        $store.Open('ReadWrite')
        $store.Add((New-Object Security.Cryptography.X509Certificates.X509Certificate2(, $cert.RawData)))
        $store.Close()
    }
    $signatures = @($catalogs | ForEach-Object { Set-AuthenticodeSignature -FilePath (Join-Path $stage $_) -Certificate $cert -HashAlgorithm SHA256 })
    Remove-Item "Cert:\LocalMachine\My\$($cert.Thumbprint)" -DeleteKey
    # New-SelfSignedCertificate also leaves a copy in the intermediate store
    Get-ChildItem Cert:\LocalMachine\CA | Where-Object Thumbprint -eq $cert.Thumbprint | Remove-Item
    foreach ($signature in $signatures) { if ($signature.Status -ne 'Valid') { throw "Signing failed: $($signature.StatusMessage)" } }

    Write-Host '3/4 Installing'
    # The driver writes its log only if this directory exists. S-1-5-19 is LocalService, the account it runs as.
    New-Item -ItemType Directory -Force $logDir | Out-Null
    icacls $logDir /grant '*S-1-5-19:(OI)(CI)M' | Out-Null
    $before = @(Get-ChildItem "$env:SystemRoot\INF\oem*.inf" | Where-Object { Select-String -Path $_.FullName -Pattern '^CatalogFile=(GudUsbDisplay|GudPhone)\.cat' -Quiet } | ForEach-Object Name)
    $published = @()
    $restart = $false
    foreach ($inf in 'GudUsbDisplay.inf', 'GudPhone.inf') {
        $output = pnputil /add-driver (Join-Path $stage $inf) /install
        $code = $LASTEXITCODE
        $output | Where-Object { $_ } | ForEach-Object { Write-Host "    $_" }
        # 259: added, but no connected device needed it. 3010: restart required.
        if ($code -notin 0, 259, 3010) { throw "pnputil failed with code $code for $inf." }
        $installed = $true
        $restart = $restart -or $code -eq 3010
        $published += [regex]::Match(($output -join "`n"), 'oem\d+\.inf').Value
    }
    if ($published -notcontains '') {
        # Older packages, pnputil keeps one that is still in use
        $before | Where-Object { $_ -notin $published } | ForEach-Object { pnputil /delete-driver $_ | Out-Null }
        Remove-Certificates $cert.Thumbprint
    }

    Get-Process GudPhone -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    New-Item -ItemType Directory -Force $programDir | Out-Null
    Copy-Item (Join-Path $stage 'GudPhone.exe') $programDir -Force
    Set-ItemProperty HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run GudPhone "`"$programDir\GudPhone.exe`""

    Write-Host '4/4 Looking for displays'
    $devices = @()
    for ($i = 0; $i -lt 10 -and -not $devices; $i++) {
        Start-Sleep -Seconds 1
        $devices = @(Get-PnpDevice -PresentOnly -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\*' -and $_.FriendlyName -eq 'GUD USB Display' })
    }
    Write-Host ''
    if (-not $devices) { Write-Host 'Done. No GUD display is connected, plug it in now.' -ForegroundColor Green }
    foreach ($device in $devices) {
        if ($device.Status -eq 'OK') { Write-Host "Done. Display is running: $($device.InstanceId)" -ForegroundColor Green }
        else { Write-Host "Installed, but the display reports $($device.Problem): $($device.InstanceId)`nSee $logDir\driver.log" -ForegroundColor Yellow }
    }
    if ($restart) { Write-Host 'Please restart Windows.' -ForegroundColor Yellow }
}
catch {
    $exitCode = 1
    Write-Host "`nNot installed: $($_.Exception.Message)" -ForegroundColor Red
    if ($cert -and -not $installed) {
        # Take back the trust given above
        foreach ($store in 'My', 'CA', 'Root', 'TrustedPublisher') {
            $path = "Cert:\LocalMachine\$store\$($cert.Thumbprint)"
            if (Test-Path $path) { if ($store -eq 'My') { Remove-Item $path -DeleteKey } else { Remove-Item $path } }
        }
    }
}
finally {
    if ($stage -and (Test-Path $stage)) { Remove-Item $stage -Recurse -Force }
}
if ($Pause) { Read-Host 'Press Enter to close' | Out-Null }
exit $exitCode
