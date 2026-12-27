[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$BundlePath
)

$ErrorActionPreference = 'Stop'
$testRoot = Join-Path $env:TEMP ("PurePiano-VST3-Install-Test-" + [Guid]::NewGuid().ToString('N'))

try {
    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $BundlePath -Destination $testRoot

    $installed = Join-Path $testRoot 'PURE PIANO.vst3'
    if (-not (Test-Path -LiteralPath $installed -PathType Container)) {
        throw 'Installer did not create the VST3 bundle.'
    }

    $installedNotices = Join-Path $installed 'THIRD_PARTY_NOTICES.md'
    if (-not (Test-Path -LiteralPath $installedNotices -PathType Leaf)) {
        throw 'Installed VST3 bundle does not contain THIRD_PARTY_NOTICES.md.'
    }
    $installedLicense = Join-Path $installed 'COPYING.libsndfile.txt'
    if (-not (Test-Path -LiteralPath $installedLicense -PathType Leaf)) {
        throw 'Installed VST3 bundle is missing the complete libsndfile LGPL license text.'
    }
    $sourceLicense = Resolve-Path (Join-Path $PSScriptRoot '..\third_party\libsndfile\COPYING')
    $sourceLicenseHash = (Get-FileHash -LiteralPath $sourceLicense.Path -Algorithm SHA256).Hash
    $installedLicenseHash = (Get-FileHash -LiteralPath $installedLicense -Algorithm SHA256).Hash
    if ($sourceLicenseHash -ne $installedLicenseHash) {
        throw 'Installed VST3 bundle libsndfile license text does not match the pinned source license.'
    }
    $measurementResources = Join-Path $installed 'Contents/Resources'
    $installedWorker = Join-Path $measurementResources 'pure_piano_measurement_cli.exe'
    if (-not (Test-Path -LiteralPath $installedWorker -PathType Leaf)) {
        throw 'Installed VST3 bundle is missing the native measurement worker.'
    }
    if ((Get-Item -LiteralPath $installedWorker).Length -le 0) {
        throw 'Installed native measurement worker is empty.'
    }

    # The native bundle must not regress to shipping the retired Python runtime.
    $legacyMeasurementFiles = Get-ChildItem -LiteralPath $installed -Recurse -Force |
        Where-Object {
            ($_.PSIsContainer -and $_.Name -eq 'measurement_engine') -or
            (!$_.PSIsContainer -and (
                $_.Extension -in @('.py', '.pyc', '.pyo', '.pyw') -or
                $_.Name -like 'requirements*.txt'
            ))
        }
    if ($legacyMeasurementFiles) {
        $legacyPaths = ($legacyMeasurementFiles | ForEach-Object { $_.FullName }) -join '; '
        throw "Installed VST3 bundle contains retired Python measurement content: $legacyPaths"
    }

    $workerOutput = & $installedWorker --help 2>&1 | Out-String
    $workerExitCode = $LASTEXITCODE
    if ($workerExitCode -ne 64 -or
        $workerOutput -notmatch 'PURE PIANO native measurement worker' -or
        $workerOutput -notmatch 'FLAC PCM16/PCM24/PCM32' -or
        $workerOutput -notmatch 'validated standalone NCW subset') {
        throw "Installed native measurement worker did not report its supported audio formats correctly (exit $workerExitCode). Output: $workerOutput"
    }
    $installedBinary = Get-ChildItem -LiteralPath (Join-Path $installed 'Contents') -Recurse -File |
        Where-Object { $_.Extension -eq '.vst3' } |
        Select-Object -First 1
    if ($null -eq $installedBinary) {
        throw 'Installed bundle does not contain the VST3 binary.'
    }

    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $BundlePath -Destination $testRoot -Force

    $backup = Get-ChildItem -LiteralPath $testRoot -Directory -Filter 'PURE PIANO.vst3.backup-*' |
        Select-Object -First 1
    if ($null -eq $backup) {
        throw 'Installer did not preserve the previous bundle during replacement.'
    }

    & (Join-Path $PSScriptRoot 'uninstall_vst3.ps1') -Destination $testRoot -Confirm:$false

    if (Test-Path -LiteralPath $installed) {
        throw 'Uninstaller did not remove the VST3 bundle.'
    }

    Write-Host 'VST3 install, upgrade backup, and uninstall smoke test passed.'

    # The --help probe intentionally exits with 64 (usage). Clear that native
    # process status so PowerShell does not propagate it as the script result.
    $global:LASTEXITCODE = 0
}
finally {
    if (Test-Path -LiteralPath $testRoot) {
        Remove-Item -LiteralPath $testRoot -Recurse -Force
    }
}
