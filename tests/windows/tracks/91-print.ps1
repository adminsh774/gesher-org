# Printing from an app process (docs/print.md). tests/apps/printapp (printapp.apk)
# runs on a Gesher device of this script's own: it asks PrintManager for its jobs,
# prints one page with its own PrintDocumentAdapter and reports each answer. Every
# call crosses from the app's process to the system server's print service, which
# serves other processes only through IPrintManager's generated Binder stub (the
# StubGen list in app/build.sh; tools/check_standin_stubs.py). Without that stub the
# app is answered as if the service did nothing: print returns null.
# Dot-sourced by run-tests.ps1 after 50-services.ps1, whose helpers (RunTimed,
# CheckOrdered, DeviceLogs, $launcher, $deviceLogs) these use.

$printApk = Join-Path $Dir 'printapp.apk'
if (-not (Test-Path $printApk) -or -not (Get-Command CheckOrdered -ErrorAction SilentlyContinue) -or -not $launcher) {
  Write-Host "FAIL  print: printapp.apk or the device helpers of 50-services.ps1 are missing"
  $failed++
  return
}

$printPkg = 'com.gesher.printapp'
$printLog = Join-Path $deviceLogs "$printPkg.log"

# The first layout comes before the print dialog only when Windows has a default
# printer (PrintSpooler.Session.run); without one the app finishes after its wait.
function PrintFirstStepAfterStart {
  $default = Get-CimInstance Win32_Printer -Filter 'Default = TRUE' -ErrorAction SilentlyContinue |
    Select-Object -First 1
  if ($default) {
    Write-Host "print: Windows default printer: $($default.Name)"
    return @('printapp: adapter onLayout preview true', 'printapp: finishing before the print dialog completes')
  }
  Write-Host 'print: Windows has no default printer'
  return @('printapp: no layout within 10 s; finishing')
}

$null = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'shutdown') 120
Remove-Item $printLog -ErrorAction SilentlyContinue
$installOut = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'install', (NoDrive $printApk)) 300
if ($LASTEXITCODE -ne 0) {
  Write-Host "FAIL  print: the device installs printapp.apk (exit $LASTEXITCODE)"
  Write-Host $installOut
  $failed++
} else {
  $out = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'launch', $printPkg, '--headless', '--keep-task') 300
  $code = $LASTEXITCODE
  $out += "`n" + (Get-Content $printLog -Raw -ErrorAction SilentlyContinue)
  $expected = @(
    'printapp: FEATURE_PRINTING true',
    'printapp: getPrintJobs before print: 0 jobs',
    'printapp: print returned a job: state CREATED, label "Gesher print probe"',
    'printapp: getPrintJobs after print: 1 jobs, the printed job is listed in state CREATED',
    'printapp: adapter onStart'
  ) + (PrintFirstStepAfterStart) + @('printapp: done')
  $passed = CheckOrdered 'print: from an app process on the Gesher device, PrintManager reaches the print service: getPrintJobs answers, print returns a CREATED job that getPrintJobs then lists, and the service calls back into the app''s adapter' $out $expected $code
  if (-not $passed) {
    Write-Host $out
    DeviceLogs
  }
}
$null = RunTimed "$Dir/dalvikvm.exe" ($launcher + 'shutdown') 120
