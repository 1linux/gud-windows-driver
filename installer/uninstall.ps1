# Removes the GUD USB display driver, its log and the certificate created by install.ps1.
param([switch]$Pause)
$ErrorActionPreference = 'Stop'
$subject = 'CN=GUD USB Display (self-signed on this PC)'

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    $arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    if ($Pause) { $arguments += ' -Pause' }
    try { $process = Start-Process powershell.exe $arguments -Verb RunAs -Wait -PassThru }
    catch { Write-Host 'Administrator rights are required.' -ForegroundColor Red; exit 1 }
    exit $process.ExitCode
}

$exitCode = 0
try {
    $packages = @(Get-ChildItem "$env:SystemRoot\INF\oem*.inf" | Where-Object { Select-String -Path $_.FullName -Pattern 'CatalogFile=GudUsbDisplay.cat' -SimpleMatch -Quiet })
    foreach ($package in $packages) {
        pnputil /delete-driver $package.Name /uninstall | Where-Object { $_ } | ForEach-Object { Write-Host "    $_" }
        if ($LASTEXITCODE -eq 3010) { Write-Host 'Please restart Windows.' -ForegroundColor Yellow }
        elseif ($LASTEXITCODE) { throw "pnputil failed with code $LASTEXITCODE for $($package.Name). The certificate was kept." }
    }
    foreach ($store in 'My', 'CA', 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $subject | ForEach-Object {
            if ($_.HasPrivateKey) { Remove-Item $_.PSPath -DeleteKey } else { Remove-Item $_.PSPath }
        }
    }
    $log = Join-Path $env:ProgramData 'GudUsbDisplay'
    if (Test-Path $log) { Remove-Item $log -Recurse -Force }
    Write-Host 'Driver and certificate removed.' -ForegroundColor Green
}
catch {
    $exitCode = 1
    Write-Host $_.Exception.Message -ForegroundColor Red
}
if ($Pause) { Read-Host 'Press Enter to close' | Out-Null }
exit $exitCode
