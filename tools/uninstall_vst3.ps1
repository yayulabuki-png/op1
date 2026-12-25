[CmdletBinding(SupportsShouldProcess = $true, ConfirmImpact = 'Medium')]
param(
    [string]$Destination = (Join-Path ([Environment]::GetFolderPath('CommonProgramFiles')) 'VST3')
)

$ErrorActionPreference = 'Stop'
$target = Join-Path ([IO.Path]::GetFullPath($Destination)) 'PURE PIANO.vst3'

if (-not (Test-Path -LiteralPath $target)) {
    Write-Host "PURE PIANO VST3 is not installed at: $target"
    exit 0
}

if ($PSCmdlet.ShouldProcess($target, 'Remove PURE PIANO VST3')) {
    Remove-Item -LiteralPath $target -Recurse -Force
    Write-Host "Removed PURE PIANO VST3 from: $target"
    Write-Host 'Restart or rescan VST3 plug-ins in your DAW.'
}
