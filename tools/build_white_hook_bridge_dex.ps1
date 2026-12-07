$ErrorActionPreference = 'Stop'
$root = 'd:\PROJECT\Android-Easy-HOOK'
$javac = 'F:\TOOLS\jdk-17\bin\javac.exe'
$java  = 'F:\TOOLS\jdk-17\bin\java.exe'
$androidJar = 'F:\TOOLS\A-SDK\platforms\android-36.1\android.jar'
$d8Jar = 'F:\TOOLS\A-SDK\build-tools\36.1.0\lib\d8.jar'

$tmp = Join-Path $root 'build-white-framework\dex-stage'
$clsDir = Join-Path $tmp 'classes'
$dexDir = Join-Path $tmp 'dex'
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $clsDir, $dexDir | Out-Null

$sources = @(
  (Join-Path $root 'plugins\white-framework\java\org\whitehook\runtime\WhiteHookBridge.java'),
  (Join-Path $root 'plugins\cos-settings-demo\java\org\easyhook\cossettings\AdvancedSettingsHooker.java')
)

Write-Host '=== javac WhiteHookBridge + AdvancedSettingsHooker ==='
& $javac -encoding UTF-8 --release 11 -cp $androidJar -d $clsDir @sources
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$classFiles = Get-ChildItem -Path $clsDir -Recurse -Filter '*.class' | Select-Object -ExpandProperty FullName
Write-Host '=== d8 -> classes.dex ==='
& $java -cp $d8Jar com.android.tools.r8.D8 --min-api 29 --lib $androidJar --output $dexDir @classFiles
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$dexPath = Join-Path $dexDir 'classes.dex'
$bytes = [System.IO.File]::ReadAllBytes($dexPath)
Write-Host ("unified runtime classes.dex size={0} bytes" -f $bytes.Length)

$hdrPath = Join-Path $root 'plugins\white-framework\runtime\white_hook_runtime_dex.h'
$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine('#pragma once')
[void]$sb.AppendLine('#include <cstddef>')
[void]$sb.AppendLine('namespace white_fw {')
[void]$sb.AppendLine('inline constexpr unsigned char kWhiteHookRuntimeDex[] = {')
for ($i = 0; $i -lt $bytes.Length; $i += 16) {
  $end = [Math]::Min($i + 15, $bytes.Length - 1)
  $chunk = for ($j = $i; $j -le $end; $j++) { ('0x{0:x2}' -f $bytes[$j]) }
  [void]$sb.AppendLine('    ' + ($chunk -join ', ') + ',')
}
[void]$sb.AppendLine('};')
[void]$sb.AppendLine(('inline constexpr std::size_t kWhiteHookRuntimeDexSize = {0}U;' -f $bytes.Length))
[void]$sb.AppendLine('}  // namespace white_fw')
[System.IO.File]::WriteAllText($hdrPath, $sb.ToString(), (New-Object System.Text.UTF8Encoding($false)))
Write-Host "header -> $hdrPath"
