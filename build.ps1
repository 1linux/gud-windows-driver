<#
Builds the driver and packs the installation ZIP into out\.

Needs Visual Studio 2022 with the C++ workload and the Windows Driver Kit 10.0.26100. Without an installed WDK pass the
extracted NuGet package Microsoft.Windows.WDK.x64 as -WdkPackage. The catalog stays unsigned, installer\install.ps1 signs
it on the target PC.
#>
param([string]$WdkPackage)
$ErrorActionPreference = 'Stop'
$sdk = '10.0.26100.0'
$kit = if ($WdkPackage) { Join-Path (Resolve-Path $WdkPackage).Path 'c' } else { "${env:ProgramFiles(x86)}\Windows Kits\10" }
$src = "$PSScriptRoot\src\GudUsbDisplay"
$out = "$PSScriptRoot\out"
$obj = "$out\obj"
$package = "$out\package"
if (-not (Test-Path "$kit\Include\$sdk\um\iddcx\1.4\IddCx.h")) { throw "WDK $sdk not found in $kit" }
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -version '[17.0,18.0)' -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (-not $vs) { throw 'Visual Studio 2022 with C++ tools not found' }

if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Force "$obj\tmh", $package | Out-Null
# The driver logs through Gud::Log instead of WPP, so the generated trace header may be empty
Set-Content "$obj\tmh\Driver.tmh" ''

@"
@echo off
call "$vs\VC\Auxiliary\Build\vcvars64.bat" $sdk >nul
cd /d "$obj"
cl /nologo /c /std:c++20 /EHsc /W4 /wd4005 /wd4324 /O2 /MT /guard:cf /GS /D_WIN64 /D_AMD64_ /DAMD64 /D_UNICODE /DUNICODE /D_ATL_NO_WIN_SUPPORT /DUMDF_DRIVER /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=25 /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=4 /DIDDCX_MINIMUM_VERSION_REQUIRED=4 /DNTDDI_VERSION=0x0A000006 /D_WIN32_WINNT=0x0A00 /I tmh /I "$kit\Include\wdf\umdf\2.25" /I "$kit\Include\$sdk\um\iddcx\1.4" /I "$kit\Include\$sdk\um" /I "$kit\Include\$sdk\shared" "$src\Driver.cpp" "$src\GudCore.cpp" "$src\TunnelTransport.cpp" "$src\tunnel.cpp" || exit /b 1
link /nologo /dll /guard:cf /out:"$package\GudUsbDisplay.dll" /implib:GudUsbDisplay.lib Driver.obj GudCore.obj TunnelTransport.obj tunnel.obj /libpath:"$kit\Lib\wdf\umdf\x64\2.25" /libpath:"$kit\Lib\$sdk\um\x64\iddcx\1.4" /libpath:"$kit\Lib\$sdk\um\x64" WdfDriverStubUm.lib iddcxstub.lib OneCoreUAP.lib avrt.lib ntdll.lib || exit /b 1
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /guard:cf /utf-8 /DWINVER=0x0A00 /D_UNICODE /DUNICODE /Fe"$package\GudPhone.exe" "$PSScriptRoot\src\GudPhone\main.cpp" /link /manifest:embed || exit /b 1
"@ | Set-Content "$obj\build.cmd" -Encoding Default
cmd /c "$obj\build.cmd"
if ($LASTEXITCODE) { throw 'Build failed' }

# 1.<year>.<day of year>.<time>, always increasing. UTC like on GitHub, otherwise local builds would seem newer
$now = (Get-Date).ToUniversalTime()
$version = '1.{0}.{1}.{2}' -f ($now.Year % 100), $now.DayOfYear, ($now.Hour * 100 + $now.Minute)
$driverVer = '{0},{1}' -f $now.ToString('MM/dd/yyyy', [Globalization.CultureInfo]::InvariantCulture), $version
(Get-Content "$src\GudUsbDisplay.inf") -replace '\$ARCH\$', 'amd64' -replace '\$UMDFVERSION\$', '2.25.0' -replace '^DriverVer=.*', "DriverVer=$driverVer" | Set-Content "$package\GudUsbDisplay.inf" -Encoding Ascii
(Get-Content "$PSScriptRoot\src\GudPhone\GudPhone.inf") -replace '\$ARCH\$', 'amd64' -replace '^DriverVer=.*', "DriverVer=$driverVer" | Set-Content "$package\GudPhone.inf" -Encoding Ascii
& "$kit\bin\$sdk\x86\Inf2Cat.exe" "/driver:$package" /os:10_X64
if ($LASTEXITCODE) { throw 'Inf2Cat failed' }

Copy-Item "$PSScriptRoot\installer\*", "$PSScriptRoot\LICENSE", "$PSScriptRoot\THIRD-PARTY.md" $package
$zip = "$out\GudUsbDisplay-$version-x64.zip"
Compress-Archive "$package\*" $zip
Get-FileHash $zip | Format-List Path, Hash
