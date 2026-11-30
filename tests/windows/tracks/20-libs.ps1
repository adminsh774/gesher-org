# Core libraries (docs/core-libs.md): AOSP's own unit tests of libutils,
# libcutils and libandroidfw, built by .github/workflows/libs.yml into
# $Dir/libs-tests. Every test runs except those listed below, each excluded
# for the reason given here and in docs/core-libs.md.
#
# Dot-sourced by run-tests.ps1 (and by libs.yml on its own), so it adds to
# $failed in the caller's scope.

$libsTests = Join-Path $Dir 'libs-tests'

# Runs a googletest executable with the exclusions given; true when every
# test that ran passed.
. "$PSScriptRoot/../helpers/GtestProcess.ps1"

function Invoke-CoreLibsTest([string] $Name, [string[]] $Exclude = @(), [int] $TimeoutSec = 900,
                             [switch] $RetryFailedTests) {
  # One gtest process and its verdict; nested so the helper stays self-contained
  # for the callers that load it on its own (test-shards.json helpers).
  function Invoke-CoreLibsGtest([string] $Exe, [string[]] $Arguments) {
    $execution = Invoke-GtestProcess -Executable $Exe -Arguments $Arguments -WorkingDirectory $libsTests -TimeoutSec $TimeoutSec
    if ($env:GESHER_CI_PROCESS_TRACE -eq '1') {
      Write-Host "INFO  gtest process: complete=$($execution.ProcessComplete) readers=$($execution.ReadersComplete) disposed=$($execution.Disposed) exit=$($execution.Exit) tasksdone=$($execution.ReaderTasksComplete) pipesclosed=$($execution.PipesClosed) pipe-output=$($execution.StdoutHandle) pipe-error=$($execution.StderrHandle)"
    }
    $text = $execution.Stdout + $execution.Stderr
    $passed = if ($text -match '\[  PASSED  \] (\d+) test') { [int] $Matches[1] } else { 0 }
    # The test's name alone: gtest's progress line ends in " (12 ms)", and a
    # parameterized test's lines add ", where GetParam() = ...".
    $failedTests = @($text -split "`r?`n" | Where-Object { $_ -match '^\[  FAILED  \] [^ ]+\.[^ ]+' } |
      ForEach-Object { ($_ -replace '^\[  FAILED  \] ', '') -replace '[ ,].*$', '' } | Sort-Object -Unique)
    $complete = -not $execution.TimedOut -and $execution.ProcessComplete -and $execution.ReadersComplete -and
      $execution.Disposed -and $execution.ReaderTasksComplete -and $execution.PipesClosed -and -not $execution.Problem
    [pscustomobject]@{ Execution = $execution; Text = $text; Passed = $passed; FailedTests = $failedTests
      Complete = $complete; Ok = $complete -and $execution.Exit -eq 0 -and $passed -gt 0 -and -not $failedTests }
  }

  $exe = Join-Path $libsTests "$Name.exe"
  if (-not (Test-Path $exe)) {
    Write-Host "FAIL  $Name (missing: $exe)"
    return $false
  }
  $arguments = @('--gtest_color=no')
  if ($Exclude) { $arguments += "--gtest_filter=-$($Exclude -join ':')" }
  $run = Invoke-CoreLibsGtest $exe $arguments
  $execution = $run.Execution
  $text = $run.Text
  $passed = $run.Passed
  $failedTests = $run.FailedTests
  $excluded = if ($Exclude) { " ($($Exclude.Count) excluded, docs/core-libs.md)" } else { '' }
  if ($run.Ok) {
    Write-Host "PASS  $Name`: $passed tests passed$excluded"
    return $true
  }
  $lines = $text -split "`r?`n"
  $messages = $lines | Select-String -Pattern 'Failure|error:|Expected|Which is|Value of|Actual' -Context 2, 4 |
    Select-Object -First 80 | Out-String
  # With -RetryFailedTests, tests that failed in a run that otherwise completed
  # (no crash, no hang) run once more on their own, under run-tests.ps1's
  # bounded retry (Check). A pass then is reported as intermittent, never as an
  # ordinary pass.
  $again = ''
  $retryTail = $null
  if ($RetryFailedTests -and $run.Complete -and $failedTests.Count -and
      (Get-Command Use-CheckRetry -ErrorAction SilentlyContinue)) {
    $first = "$($failedTests.Count) failed: $($failedTests -join ', ')"
    if (Use-CheckRetry $Name $first $messages) {
      $retry = Invoke-CoreLibsGtest $exe @('--gtest_color=no', "--gtest_filter=$($failedTests -join ':')")
      if ($retry.Ok -and $retry.Passed -eq $failedTests.Count) {
        Write-Host "PASS  $Name`: $($passed + $retry.Passed) tests passed$excluded (passed on retry; first attempt: $first)"
        Register-RetriedCheck $Name $first
        return $true
      }
      $retryWhy = if ($retry.Execution.TimedOut) { "timed out after $TimeoutSec s" } elseif ($null -ne $retry.Execution.Exit) { 'exit 0x{0:X8}' -f $retry.Execution.Exit } else { 'incomplete process' }
      $again = "; the retry of the failed tests failed too ($retryWhy, $($retry.Passed) passed, $($retry.FailedTests.Count) failed)"
      $retryTail = $retry.Text -split "`r?`n" | Select-Object -Last 40
    }
  }
  $why = if ($execution.TimedOut) { "timed out after $TimeoutSec s" } elseif ($null -ne $execution.Exit) { 'exit 0x{0:X8}' -f $execution.Exit } else { 'incomplete process' }
  if ($execution.Problem) { $why += '; ' + $execution.Problem }
  Write-Host "FAIL  $Name`: $why, $passed passed, $($failedTests.Count) failed$excluded$again"
  foreach ($t in $failedTests) { Write-Host "        $t" }
  # The failures' messages, and the end of the output (a crash, a hang).
  $messages | Out-Host
  Write-Host '        ...'
  $lines | Select-Object -Last 40 | Out-Host
  if ($retryTail) {
    Write-Host '        ... the retry:'
    $retryTail | Out-Host
  }
  return $false
}

# libutils_binder_test and its custom-allocator variant (libutils/binder).
foreach ($t in 'libutils_binder_test', 'libutils_binder_test_custom_allocator') {
  if (-not (Invoke-CoreLibsTest $t -RetryFailedTests)) { $failed++ }
}

# libutils_test (libutils).
if (-not (Invoke-CoreLibsTest 'libutils_test' -RetryFailedTests)) { $failed++ }

# libcutils_test (libcutils). android_get_control_socket binds under
# /dev/socket, init's socket directory, which gesher-base's paths do not have.
if (-not (Invoke-CoreLibsTest 'libcutils_test' -RetryFailedTests -Exclude @('SocketsTest.android_get_control_socket'))) {
  $failed++
}

# libandroidfw_tests (frameworks/base/libs/androidfw), on its tests/data.
# ObbFile_test writes into $EXTERNAL_STORAGE, which Android sets for apps.
$externalStorage = Join-Path ([IO.Path]::GetTempPath()) "gesher-libs-sdcard-$PID"
New-Item -ItemType Directory -Force $externalStorage | Out-Null
$env:EXTERNAL_STORAGE = $externalStorage.Replace([char]92, [char]47)
try {
  if (-not (Invoke-CoreLibsTest 'libandroidfw_tests' -RetryFailedTests)) { $failed++ }
} finally {
  Remove-Item Env:EXTERNAL_STORAGE
  Remove-Item -Recurse -Force $externalStorage -ErrorAction SilentlyContinue
}
