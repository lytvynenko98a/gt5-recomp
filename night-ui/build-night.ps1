# Builds the WPF Night Run prototype (GT5Night.exe) with the C# compiler and WPF assemblies
# that ship with Windows.  It is a parallel UI prototype: the original WinForms launcher is
# untouched until the WPF pages reach feature parity.
$ErrorActionPreference = "Continue"
$root = Split-Path $PSScriptRoot -Parent
$csc = @("$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe", "$env:WINDIR\Microsoft.NET\Framework\v4.0.30319\csc.exe") |
       Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $csc) { Write-Host "night-ui: .NET Framework 4 with WPF is required." -ForegroundColor Yellow; exit 1 }
$wpf = Join-Path (Split-Path $csc -Parent) "WPF"
$xaml = Join-Path $PSScriptRoot "NightUi.xaml"
$track = Join-Path $PSScriptRoot "track-geometry.txt"
$source = Join-Path $PSScriptRoot "NightApp.cs"
$out = Join-Path $root "GT5Night.exe"
$tmp = Join-Path $root ("GT5Night.new-" + [Guid]::NewGuid().ToString("N") + ".exe")
$refs = @(
    "/r:System.dll", "/r:System.Core.dll", "/r:System.Xaml.dll",
    ("/r:" + (Join-Path $wpf "WindowsBase.dll")),
    ("/r:" + (Join-Path $wpf "PresentationCore.dll")),
    ("/r:" + (Join-Path $wpf "PresentationFramework.dll"))
)
$args2 = @("/nologo", "/target:winexe", "/optimize+", "/codepage:65001", "/out:$tmp") + $refs +
         @("/resource:$xaml,GT5Night.NightUi.xaml", "/resource:$track,GT5Night.track-geometry.txt", $source)
$result = & $csc @args2 2>&1
if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $tmp)) {
    Write-Host "night-ui: build failed" -ForegroundColor Yellow
    $result | ForEach-Object { Write-Host "  $_" }
    exit 1
}
try {
    Move-Item -LiteralPath $tmp -Destination $out -Force -ErrorAction Stop
    Write-Host "night-ui: built GT5Night.exe (WPF prototype)"
} catch {
    $old = "$out.old-" + (Get-Date -Format "yyyyMMddHHmmss")
    try {
        if (Test-Path -LiteralPath $out) { Rename-Item -LiteralPath $out -NewName (Split-Path $old -Leaf) -ErrorAction Stop }
        Move-Item -LiteralPath $tmp -Destination $out -ErrorAction Stop
        Write-Host "night-ui: built GT5Night.exe (previous prototype is open and was set aside)"
    } catch {
        Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue
        Write-Host "night-ui: GT5Night.exe is open and could not be replaced." -ForegroundColor Yellow
        exit 1
    }
}
exit 0
