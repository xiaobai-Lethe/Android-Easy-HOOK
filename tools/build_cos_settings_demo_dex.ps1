param(
    [string]$AndroidJar = "F:\TOOLS\A-SDK\platforms\android-36.1\android.jar",
    [string]$D8Jar = "F:\TOOLS\A-SDK\build-tools\36.1.0\lib\d8.jar",
    [string]$Javac = "F:\TOOLS\jdk-17\bin\javac.exe",
    [string]$Java = "F:\TOOLS\jdk-17\bin\java.exe"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$src = Join-Path $repoRoot "plugins\cos-settings-demo\java\org\easyhook\cossettings\AdvancedSettingsHooker.java"
$outHeader = Join-Path $repoRoot "plugins\cos-settings-demo\advanced_settings_hooker_dex.h"
$buildDir = Join-Path $repoRoot "build-cos-settings-demo-dex"
$classesDir = Join-Path $buildDir "classes"

foreach ($p in @($src, $AndroidJar, $D8Jar, $Javac, $Java)) {
    if (-not (Test-Path -LiteralPath $p)) {
        throw "Missing required path: $p"
    }
}

if (Test-Path $buildDir) { Remove-Item -Recurse -Force $buildDir }
New-Item -ItemType Directory -Force -Path $classesDir | Out-Null

Write-Host "=== javac ==="
& $Javac -encoding UTF-8 --release 8 -cp $AndroidJar -d $classesDir $src
if ($LASTEXITCODE -ne 0) { throw "javac failed with $LASTEXITCODE" }

Write-Host "=== d8 ==="
$classFiles = Get-ChildItem -Path $classesDir -Recurse -Filter "*.class" | Select-Object -ExpandProperty FullName
& $Java -cp $D8Jar com.android.tools.r8.D8 --min-api 30 --release --lib $AndroidJar --output $buildDir @classFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed with $LASTEXITCODE" }

$dexPath = Join-Path $buildDir "classes.dex"
$bytes = [System.IO.File]::ReadAllBytes($dexPath)
Write-Host "classes.dex size=$($bytes.Length) bytes"

$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine("#pragma once")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("#include <cstddef>")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("// Auto-generated from AdvancedSettingsHooker.java by tools/build_cos_settings_demo_dex.ps1")
[void]$sb.AppendLine("namespace easy_user_hooks::cos_settings_demo {")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("inline constexpr unsigned char kAdvancedSettingsHookerDex[] = {")
for ($i = 0; $i -lt $bytes.Length; $i += 16) {
    $end = [Math]::Min($i + 16, $bytes.Length)
    $chunk = for ($j = $i; $j -lt $end; $j++) { "0x{0:x2}" -f $bytes[$j] }
    $suffix = if ($end -lt $bytes.Length) { "," } else { "" }
    [void]$sb.AppendLine("    " + ($chunk -join ", ") + $suffix)
}
[void]$sb.AppendLine("};")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("inline constexpr std::size_t kAdvancedSettingsHookerDexSize = sizeof(kAdvancedSettingsHookerDex);")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("}  // namespace easy_user_hooks::cos_settings_demo")

[System.IO.File]::WriteAllText($outHeader, $sb.ToString(), (New-Object System.Text.UTF8Encoding($false)))
Remove-Item -Recurse -Force $buildDir
Write-Host "header -> $outHeader"
