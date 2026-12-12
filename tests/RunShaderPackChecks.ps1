<#
.SYNOPSIS
Runs native mesh capture, G-buffer/deferred/post rendering, and diagnostics without opening a window.
.PARAMETER ShaderPacks
Existing local shader-pack ZIP archives to check with repeated textures and a separate alpha-cutout mesh.
.PARAMETER Executable
Mine-imator built with OpenGL and MINEIMATOR_BUILD_SHADER_PACK_TESTS enabled.
.PARAMETER OutputDirectory
One directory for the JSON report, native input image, and each pack's finite output image.
.PARAMETER Width
Native fixture width; defaults to a practical preview resolution for multilevel shader effects.
.PARAMETER Height
Native fixture height; defaults to 720 pixels.
.PARAMETER Frames
Consecutive frames per pack, preserving the same target history; defaults to three.
.PARAMETER View
Scene, distant editor camera, upward sky, or underwater view using the same output directory.
.PARAMETER Project
Optional modern .miproject to load with its saved camera and render through preview and final paths.
.PARAMETER RuntimeDirectory
Existing installation containing Data; used for project checks without copying runtime assets.
.OUTPUTS
Prints pack results and exits with the diagnostic process code; a passing smoke check is not compatibility proof.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string[]] $ShaderPacks,
    [string] $Executable = "$PSScriptRoot\..\build-release\Mine-imator.exe",
    [string] $OutputDirectory = "$PSScriptRoot\..\build-release\shaderpack-check",
    [ValidateRange(32, 8192)]
    [int] $Width = 1280,
    [ValidateRange(32, 8192)]
    [int] $Height = 720,
    [ValidateRange(1, 120)]
    [int] $Frames = 3,
    [ValidateSet('scene', 'distant', 'sky', 'underwater')]
    [string] $View = 'scene',
    [string] $Project = '',
    [string] $RuntimeDirectory = "$PSScriptRoot\..\install\Mine-imator"
)

$ErrorActionPreference = 'Stop'
$executableItem = Resolve-Path -LiteralPath $Executable
$executablePath = $executableItem.Path
$absoluteOutputDirectory = [System.IO.Path]::GetFullPath($OutputDirectory)
$reportPath = Join-Path -Path $absoluteOutputDirectory -ChildPath 'report.json'
$sizeArgument = '--size={0}x{1}' -f $Width, $Height
$frameArgument = '--frames={0}' -f $Frames
$diagnosticArguments = @('--shaderpack-check', $reportPath, $sizeArgument, $frameArgument, "--view=$View")
if ($Project -ne '') {
    $projectItem = Resolve-Path -LiteralPath $Project
    $diagnosticArguments += '--project=' + $projectItem.Path
    $runtimeItem = Resolve-Path -LiteralPath $RuntimeDirectory
    $diagnosticArguments += '--runtime=' + $runtimeItem.Path
}
foreach ($archivePath in $ShaderPacks) {
    $archiveItem = Resolve-Path -LiteralPath $archivePath
    $diagnosticArguments += $archiveItem.Path
}

# Windows filenames cannot contain double quotes; quote each resolved file argument for CreateProcess.
$quotedArguments = foreach ($argument in $diagnosticArguments) {
    '"' + $argument + '"'
}
$executableDirectory = Split-Path -Path $executablePath -Parent
$processOptions = @{
    FilePath = $executablePath
    ArgumentList = $quotedArguments -join ' '
    WorkingDirectory = $executableDirectory
    WindowStyle = 'Hidden'
    PassThru = $true
    Wait = $true
}
$startedAt = [DateTime]::UtcNow
$diagnosticProcess = Start-Process @processOptions
if (!(Test-Path -LiteralPath $reportPath)) {
    throw "The diagnostic process produced no report; exit code $($diagnosticProcess.ExitCode)."
}
$reportItem = Get-Item -LiteralPath $reportPath
if ($reportItem.LastWriteTimeUtc -lt $startedAt) {
    throw "The diagnostic process did not update the report; exit code $($diagnosticProcess.ExitCode)."
}
$reportText = Get-Content -LiteralPath $reportPath -Raw
$report = ConvertFrom-Json -InputObject $reportText
if ($report.startupError) {
    Write-Output $report.startupError
}
if ($report.temporalBufferError) {
    Write-Output $report.temporalBufferError
}
if ($report.projectError) {
    Write-Output $report.projectError
}
$rows = foreach ($pack in $report.packs) {
    $errorLines = $pack.error -split '\r?\n'
    [PSCustomObject]@{
        Pack = [System.IO.Path]::GetFileName($pack.archive)
        Opened = $pack.opened
        Captured = $pack.captured
        Applied = $pack.applied
        NonfinitePixels = $pack.pixels.nonfinitePixels
        SmokePassed = $pack.smokeCheckPassed
        ShadowVerified = $pack.shadowDepthVerified
        WaterVerified = $pack.waterDepthVerified
        Error = $errorLines[0]
    }
}
$rows | Format-Table -AutoSize
Write-Output "Report: $reportPath"
exit $diagnosticProcess.ExitCode
