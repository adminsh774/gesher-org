# Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0
# Dot-sourced from the required services track after the browse gate (N46).
# Two registrar processes register through the production NsdManager (Windows
# DnsServiceRegister); NsdLoopbackWindowsTest browses, resolves and subscribes from
# another process, observes a conflict rename, an unregistration and a client death.
# An independent raw-wire peer supplies binary TXT and a goodbye on each family.
# Every machine-local loopback: a second physical peer is not exercised here.
$nsdPython = (Get-Command python -ErrorAction Stop).Source
$nsdAdapter = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop |
  Where-Object { $_.AddressState -eq 'Preferred' -and $_.IPAddress -ne '127.0.0.1' -and
    (Get-NetIPInterface -InterfaceIndex $_.InterfaceIndex -AddressFamily IPv4).ConnectionState -eq 'Connected' } |
  Select-Object -First 1
if ($null -eq $nsdAdapter) { throw 'NSD resolve/register gate requires a real IPv4 interface' }
$nsdFamilies = @(@{ Family = 4; Address = $nsdAdapter.IPAddress; Index = $nsdAdapter.InterfaceIndex })
$nsdV6 = Get-NetIPAddress -InterfaceAlias $nsdAdapter.InterfaceAlias -AddressFamily IPv6 -ErrorAction SilentlyContinue |
  Where-Object { $_.AddressState -eq 'Preferred' -and $_.IPAddress -ne '::1' } | Select-Object -First 1
if ($null -ne $nsdV6) { $nsdFamilies += @{ Family = 6; Address = $nsdV6.IPAddress; Index = $nsdV6.InterfaceIndex } }
else { Write-Host 'NSD resolve IPv6 peer not exercised: selected interface has no preferred IPv6 address' }

function Start-NsdProcess([string] $Exe, [string[]] $Arguments) {
  $info = [Diagnostics.ProcessStartInfo]::new($Exe)
  $info.UseShellExecute = $false
  foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
  [Diagnostics.Process]::Start($info)
}

foreach ($nsdFamily in $nsdFamilies) {
  $nsdNonce = [Guid]::NewGuid().ToString('N').Substring(0, 12)
  $nsdRegType = "_gr$nsdNonce._tcp"
  # Lower case: Windows advertises a non-ASCII label lower-cased (see NsdManager).
  $nsdRegName = "reg שלום $nsdNonce"
  $nsdPeerType = "_gs$nsdNonce._tcp"
  $nsdPeerInstance = "Owned.שלום\$nsdNonce"
  $nsdControl = Join-Path $Dir "nsd-reg-$nsdNonce"
  $nsdPeerControl = Join-Path $nsdControl 'peer'
  New-Item -ItemType Directory -Force $nsdPeerControl | Out-Null
  $nsdPort = [string](20000 + (Get-Random -Maximum 20000))
  $nsdProcesses = @()
  $nsdKiller = $null
  try {
    $nsdProcesses += Start-NsdProcess $nsdPython @((Join-Path $PSScriptRoot '../nsd/windows_peer.py'),
      '--control', $nsdPeerControl, '--type', $nsdPeerType, '--instance', $nsdPeerInstance,
      '--index', [string]$nsdFamily.Index, '--address', [string]$nsdFamily.Address,
      '--family', [string]$nsdFamily.Family)
    foreach ($nsdMode in 'unregister', 'die', 'exit') {
      $nsdName = switch ($nsdMode) { 'die' { "$nsdRegName-d" } 'exit' { "$nsdRegName-x" } default { $nsdRegName } }
      $nsdProcesses += Start-NsdProcess "$Dir/dalvikvm.exe" ($dvmContracts + @('gesher.services.NsdRegistrarFixture',
        $nsdRegType, $nsdName, $nsdPort, (NoDrive $nsdControl), $nsdMode))
    }
    # Client death as Gesher causes it (force-stop, uninstall): TerminateProcess on
    # the registrar, when the test asks for it by creating 'die'.
    $nsdKiller = Start-Job -ArgumentList (Join-Path $nsdControl 'die'), $nsdProcesses[2].Id -ScriptBlock {
      param($file, $id)
      $deadline = [DateTime]::UtcNow.AddSeconds(220)
      while (-not (Test-Path $file) -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 50 }
      if (Test-Path $file) { Stop-Process -Id $id -Force }
    }
    $nsdDeadline = [DateTime]::UtcNow.AddSeconds(15)
    while (-not (Test-Path (Join-Path $nsdPeerControl 'ready'))) {
      if ($nsdProcesses[0].HasExited) { throw "Independent NSD peer failed with exit $($nsdProcesses[0].ExitCode)" }
      if ([DateTime]::UtcNow -gt $nsdDeadline) { throw 'Independent NSD peer did not become ready' }
      Start-Sleep -Milliseconds 50
    }
    CheckTimed "services: Windows DNS-SD IPv$($nsdFamily.Family) registration, cross-process resolve, subscriptions, conflict, terminated and exited registrars, binary TXT" "$Dir/dalvikvm.exe" `
      ($dvmContracts + 'gesher.services.NsdLoopbackWindowsTest' + @($nsdRegType, $nsdRegName, $nsdPort,
        (NoDrive $nsdControl), [string]$nsdAdapter.InterfaceIndex, $nsdPeerType, $nsdPeerInstance,
        [string]$nsdFamily.Family, [string]$nsdFamily.Address)) `
      @('NsdLoopbackWindowsTest all passed:', 'nativeSockets=0', 'nativeRegistrations=0') 300 -Publish
    foreach ($nsdEnded in @(@{ Process = $nsdProcesses[2]; Name = 'terminated' }, @{ Process = $nsdProcesses[3]; Name = 'exiting' })) {
      if (-not $nsdEnded.Process.WaitForExit(10000)) { throw "The $($nsdEnded.Name) registrar did not end" }
    }
    if ($nsdProcesses[2].ExitCode -ne 1) { Write-Host "INFO  terminated registrar exit code $($nsdProcesses[2].ExitCode)" }
  } finally {
    if ($null -ne $nsdKiller) { Stop-Job $nsdKiller -ErrorAction SilentlyContinue; Remove-Job $nsdKiller -Force -ErrorAction SilentlyContinue }
    foreach ($nsdProcess in $nsdProcesses) {
      if ($null -ne $nsdProcess) {
        if (-not $nsdProcess.HasExited) { $nsdProcess.Kill(); $nsdProcess.WaitForExit() }
        $nsdProcess.Dispose()
      }
    }
  }
}
