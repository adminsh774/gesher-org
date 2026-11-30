# Read-only dynamic code on Windows, from services-tests.dex (tests/dex-services) with the
# interpreter: the real ART rule of patches/art/0810 for writable DEX files at target SDK 33,
# 34 and 36, and the standalone launch's code selection (com.gesher.app.ApkCode). Dot-sourced
# by run-tests.ps1, using Check, RunTimed, NoDrive, $Dir and $root from there.

Copy-Item "$Dir/framework-res.apk" (Join-Path $root 'system/framework') -Force
Copy-Item "$Dir/build.prop" (Join-Path $root 'system') -Force
$bcpDynamic = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$dvmDynamic = @("-Xbootclasspath:$bcpDynamic", "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false',
  '-cp', (NoDrive "$Dir/services-tests.dex"))
$dynamicRoot = Join-Path $root 'dynamic-code'
Remove-Item -LiteralPath $dynamicRoot -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $dynamicRoot | Out-Null

# A fresh VM per target SDK: writable DEX is refused from 34 (Android's default
# DexFile.ENFORCE_READ_ONLY_JAVA_DCL threshold) and loaded at 33; read-only and in-memory
# code load at both. The boot jars above are writable build outputs: they are the runtime's
# read-only system image (patches/art/0812, issue 769) and reopen at every target, while a
# writable copy of one is refused like any other app file.
foreach ($dynamicTarget in 33, 34, 36) {
  $dynamicOut = RunTimed "$Dir/dalvikvm.exe" ($dvmDynamic + @('gesher.services.DynamicCodeAdmissionTest', "$dynamicTarget",
    (NoDrive "$Dir/services-tests.dex"), (NoDrive (Join-Path $dynamicRoot 'admission')))) 120
  $dynamicCode = $LASTEXITCODE
  $dynamicExpect = if ($dynamicTarget -ge 34) { "target $dynamicTarget rejected: Writable dex file '" } else { "target $dynamicTarget loaded the writable file" }
  Check "dynamic code: target $dynamicTarget writable/read-only/in-memory/boot-jar DEX on the real ART rule" {
    if ($dynamicCode -ne 0) { throw "Dynamic-code admission failed: $dynamicOut" }
    $global:LASTEXITCODE = 0
    $dynamicOut
  } @($dynamicExpect, "DynamicCodeAdmissionTest: target $dynamicTarget reopened 5 boot jars",
    "DynamicCodeAdmissionTest all passed: target $dynamicTarget")
}

# The standalone launch's code selection on real files in a scratch profile.
$apkCodeData = Join-Path $dynamicRoot 'apk-code-profile'
New-Item -ItemType Directory -Force $apkCodeData | Out-Null
$previousAndroidData = $env:ANDROID_DATA
try {
  $env:ANDROID_DATA = NoDrive $apkCodeData
  $apkCodeOut = RunTimed "$Dir/dalvikvm.exe" ($dvmDynamic + 'gesher.services.ApkCodeContractTest') 120
  $apkCodeExit = $LASTEXITCODE
} finally {
  $env:ANDROID_DATA = $previousAndroidData
}
Check 'dynamic code: standalone launch stages writable code once, read-only and content-addressed' {
  if ($apkCodeExit -ne 0) { throw "ApkCode contract failed: $apkCodeOut" }
  $global:LASTEXITCODE = 0
  $apkCodeOut
} @('ApkCodeContractTest all passed:')

# Leases are per process and survive the sweep: while one process holds copy A and has
# staged copy B (sweeping), another process must not get an exclusive lock on A's lock file.
$leaseData = Join-Path $dynamicRoot 'lease-profile'
$leaseFlags = Join-Path $dynamicRoot 'lease-flags'
New-Item -ItemType Directory -Force $leaseData, $leaseFlags | Out-Null
$holder = $null
$probeOut = ''
$probeExit = -1
$holderOut = ''
$holderExit = -1
try {
  $env:ANDROID_DATA = NoDrive $leaseData
  $holder = StartTimed "$Dir/dalvikvm.exe" ($dvmDynamic + @('gesher.services.ApkCodeContractTest', 'hold', (NoDrive $leaseFlags)))
  $env:ANDROID_DATA = $previousAndroidData
  $swept = Join-Path $leaseFlags 'swept.flag'
  for ($i = 0; $i -lt 600 -and -not (Test-Path -LiteralPath $swept) -and -not $holder.Process.HasExited; $i++) { Start-Sleep -Milliseconds 100 }
  if (Test-Path -LiteralPath $swept) {
    $leasedName = (Get-Content -LiteralPath $swept -Raw).Trim()
    $probeOut = RunTimed "$Dir/dalvikvm.exe" ($dvmDynamic + @('gesher.services.ApkCodeContractTest', 'probe',
      (NoDrive (Join-Path $leaseData "standalone-code/$leasedName.lock")))) 120
    $probeExit = $LASTEXITCODE
  }
} finally {
  $env:ANDROID_DATA = $previousAndroidData
  [IO.File]::WriteAllText((Join-Path $leaseFlags 'release.flag'), 'done')
  if ($holder) {
    $holderOut = WaitTimed $holder 120
    $holderExit = $LASTEXITCODE
  }
}
Check 'dynamic code: a leased standalone copy survives another process and another launch sweeping' {
  if ($probeExit -ne 0) { throw "Lease probe failed ($probeExit): $probeOut`nholder: $holderOut" }
  if ($holderExit -ne 0) { throw "Lease holder failed ($holderExit): $holderOut" }
  $global:LASTEXITCODE = 0
  $probeOut + $holderOut
} @('lease probe refused the exclusive lock', 'lease holder passed:')
