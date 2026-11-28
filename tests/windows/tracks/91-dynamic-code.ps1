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
# code load at both.
foreach ($dynamicTarget in 33, 34, 36) {
  $dynamicOut = RunTimed "$Dir/dalvikvm.exe" ($dvmDynamic + @('gesher.services.DynamicCodeAdmissionTest', "$dynamicTarget",
    (NoDrive "$Dir/services-tests.dex"), (NoDrive (Join-Path $dynamicRoot 'admission')))) 120
  $dynamicCode = $LASTEXITCODE
  $dynamicExpect = if ($dynamicTarget -ge 34) { "target $dynamicTarget rejected: Writable dex file '" } else { "target $dynamicTarget loaded the writable file" }
  Check "dynamic code: target $dynamicTarget writable/read-only/in-memory DEX on the real ART rule" {
    if ($dynamicCode -ne 0) { throw "Dynamic-code admission failed: $dynamicOut" }
    $global:LASTEXITCODE = 0
    $dynamicOut
  } @($dynamicExpect, "DynamicCodeAdmissionTest all passed: target $dynamicTarget")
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
