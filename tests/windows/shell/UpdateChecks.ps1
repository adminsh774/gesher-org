param([string] $UpdaterPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-update.ps1'))

$ErrorActionPreference = 'Stop'
# Exercise actual production functions. Substitute only network, PE metadata and
# process creation boundaries; real installation is tested by the package CI job.
$tokens = $null; $parseErrors = $null
$null = [System.Management.Automation.Language.Parser]::ParseFile(
    [IO.Path]::GetFullPath($UpdaterPath), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
. $UpdaterPath
$installerVersionReader = ${function:Get-GesherUpdateInstallerVersion}
$script:Checks = 0
function Assert-Update([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
    $script:Checks++
}
function Assert-UpdateThrows([scriptblock] $Action, [string] $Message) {
    $threw = $false
    try { & $Action | Out-Null } catch { $threw = $true }
    Assert-Update $threw $Message
}
function Assert-Rejected([scriptblock] $Action, [string] $Reason, [string] $Message) {
    $failure = $null
    try { & $Action | Out-Null } catch { $failure = $_ }
    Assert-Update ($null -ne $failure) $Message
    Assert-Update ((Get-GesherUpdateProvenanceReason $failure) -ceq $Reason) "$Message (reason: $failure)"
    Assert-Update ($failure.Exception.Data['GesherUpdateProvenance'] -ceq $Reason) "$Message (no typed reason)"
}
function Assert-InvalidRelease($Metadata, [string] $Message) {
    $release = $null
    try { $release = ConvertTo-GesherUpdateRelease -Metadata $Metadata } catch { }
    Assert-Update ($null -eq $release) $Message
}
$script:Payload = [Text.Encoding]::UTF8.GetBytes('Gesher release installer fixture')
function Get-FixtureSha256([byte[]] $Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash($Bytes))).Replace('-', '').ToLowerInvariant() }
    finally { $sha.Dispose() }
}
$script:PayloadHash = Get-FixtureSha256 $script:Payload
# SHA256SUMS.txt exactly as the CI package job writes it and the publisher checks it.
function New-ChecksumBytes([string] $Version = '0.2.0', [string] $InstallerHash = $script:PayloadHash) {
    [Text.Encoding]::ASCII.GetBytes("$InstallerHash  gesher-setup-$Version.exe`r`n" + ('0' * 64) + "  gesher-$Version-portable.zip`r`n")
}
$script:Checksums = New-ChecksumBytes
function New-ReleaseMetadata([string] $Version = '0.2.0') {
    [PSCustomObject]@{
        tag_name = "v$Version"
        html_url = "https://github.com/gesher-runtime/gesher/releases/tag/v$Version"
        draft = $false
        prerelease = $false
        assets = @([PSCustomObject]@{
            name = "gesher-setup-$Version.exe"
            browser_download_url = "https://github.com/gesher-runtime/gesher/releases/download/v$Version/gesher-setup-$Version.exe"
            size = $script:Payload.Length
            state = 'uploaded'
            digest = "sha256:$script:PayloadHash"
        }, [PSCustomObject]@{
            name = 'SHA256SUMS.txt'
            browser_download_url = "https://github.com/gesher-runtime/gesher/releases/download/v$Version/SHA256SUMS.txt"
            size = $script:Checksums.Length
            state = 'uploaded'
            digest = "sha256:$(Get-FixtureSha256 $script:Checksums)"
        })
    }
}
$script:MetadataCalls = 0
$script:MetadataMode = 'release'
$script:MetadataJson = New-ReleaseMetadata | ConvertTo-Json -Depth 8
function Invoke-GesherUpdateMetadataRequest {
    param([Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None)
    $script:MetadataCalls++
    $CancellationToken.ThrowIfCancellationRequested()
    switch ($script:MetadataMode) {
        'missing' { return $null }
        'forbidden' { throw [Net.WebException]::new('GitHub HTTP 403: rate limit') }
        'timeout' { throw [TimeoutException]::new('GitHub request timed out') }
        'invalid' { return '{invalid JSON' }
        default { return $script:MetadataJson }
    }
}
$script:DownloadCalls = 0
$script:DownloadMode = 'complete'
function Invoke-GesherUpdateDownload {
    param([uri] $Uri, [string] $Path, [long] $ExpectedSize,
        [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None)
    $CancellationToken.ThrowIfCancellationRequested()
    if ($Uri.AbsoluteUri.EndsWith('/SHA256SUMS.txt')) {
        $script:ChecksumDownloads++
        if ($ExpectedSize -ne $script:ChecksumBytes.Length -and $script:ChecksumMode -ne 'truncated') { throw 'Checksum list requested with the wrong size' }
        [IO.File]::WriteAllBytes($Path, $script:ChecksumBytes)
        return
    }
    $script:DownloadCalls++
    $script:DownloadUri = $Uri.AbsoluteUri
    switch ($script:DownloadMode) {
        'partial' {
            [IO.File]::WriteAllBytes($Path, $script:Payload[0..4])
            throw [IO.IOException]::new('Connection ended during download')
        }
        'cancel' {
            [IO.File]::WriteAllBytes($Path, $script:Payload[0..4])
            throw [OperationCanceledException]::new('Download cancelled')
        }
        'truncated' { [IO.File]::WriteAllBytes($Path, $script:Payload[0..4]); return }
        'corrupt' { [IO.File]::WriteAllBytes($Path, [byte[]]::new($script:Payload.Length)); return }
        default { [IO.File]::WriteAllBytes($Path, $script:Payload) }
    }
}
$script:ChecksumDownloads = 0
$script:ChecksumMode = 'valid'
$script:ChecksumBytes = $script:Checksums
$script:InstallerVersion = '0.2.0'
function Get-GesherUpdateInstallerVersion([string] $Path) { $script:InstallerVersion }
# WinVerifyTrust itself is exercised on real files by UpdateSignatureChecks.ps1.
# Here the verdict is a fixture so that the policy decision is tested on every host.
$script:Signature = [pscustomobject]@{ Status = 'Unsigned'; Code = 0x800B0100; Subject = $null; ChainSha256 = @(); Timestamped = $false }
$script:SignatureCalls = 0
function Get-GesherUpdateSignature([string] $Path, [IO.FileStream] $Stream) {
    $script:SignatureCalls++
    if (-not $Stream.CanRead -or $Stream.CanWrite) { throw 'The signature was not checked through the read-only verified handle' }
    $script:Signature
}
$script:Policy = $null
$productionPolicy = ${function:Get-GesherUpdatePublisherPolicy}
function Get-GesherUpdatePublisherPolicy { if ($script:Policy) { $script:Policy } else { & $productionPolicy } }
$script:ProcessCalls = 0
$script:ProcessFailure = $false
function Start-GesherUpdateProcess {
    param([string] $Path, $Arguments, [string] $WorkingDirectory)
    $script:ProcessCalls++
    $script:StartedInstaller = $Path
    $script:StartedArguments = @($Arguments) -join ' '
    $script:StartedDirectory = $WorkingDirectory
    if ($script:ProcessFailure) { throw [ComponentModel.Win32Exception]::new('Installer could not start') }
    [Diagnostics.Process]::GetCurrentProcess()
}
$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$work = Join-Path $tempRoot ('gesher update checks ' + [char]0x05E9 + ' ' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
try {
    Assert-Update ((ConvertTo-GesherInstallerVersion '0.2.0') -ceq '0.2.0') 'Canonical installer version was changed'
    Assert-Update ((ConvertTo-GesherInstallerVersion ('0.2.0' + (' ' * 43))) -ceq '0.2.0') 'Inno Setup ASCII version padding was not removed'
    Assert-Update ((ConvertTo-GesherInstallerVersion ('0.2.0.526' + (' ' * 39))) -ceq '0.2.0.526') 'CI build installer version was rejected'
    foreach ($invalid in @($null, '', 42, ' 0.2.0', "0.2.0`t", "0.2.0`r`n", '0 .2.0',
        '0.2.0.0   ', '0.2.0.01 ', '0.2.0.65536 ', '0.2.0.1.2 ', '01.2.0 ', 'v0.2.0 ', '0.2.0-beta ', '0.2.65536 ')) {
        Assert-Update ($null -eq (ConvertTo-GesherInstallerVersion $invalid)) "Invalid padded installer version accepted: $invalid"
    }
    if ([Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT) {
        # Exercise FileVersionInfo itself via the saved production reader.
        # A PE version resource with the same padding as the actual Inno artifact
        # prevents fixture-only normalization from hiding a Windows read failure.
        $versionFixture = Join-Path $work 'installer-version-fixture.dll'
        $paddedVersion = '0.2.0' + (' ' * 43)
        Add-Type -OutputAssembly $versionFixture -TypeDefinition @"
using System.Reflection;
[assembly: AssemblyVersion("0.2.0.0")]
[assembly: AssemblyFileVersion("0.2.0.0")]
[assembly: AssemblyInformationalVersion("$paddedVersion")]
public static class GesherInstallerVersionFixture {}
"@
        $rawFixtureVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($versionFixture).ProductVersion
        Assert-Update ($rawFixtureVersion -ceq $paddedVersion) 'Windows fixture did not retain the Inno-style ProductVersion padding'
        Assert-Update ((& $installerVersionReader -Path $versionFixture) -ceq '0.2.0') 'Actual Windows installer-version reader rejected padded PE metadata'
    }
    $install = Join-Path $work 'installed Gesher'
    $downloads = Join-Path $work 'downloads'
    New-Item -ItemType Directory -Path $install, $downloads | Out-Null
    $versionPath = Join-Path $install 'gesher-version.ini'
    Assert-Update ($null -eq (Get-GesherInstalledVersion -InstallDirectory $install)) 'Missing installation version was invented'
    $unknown = Get-GesherUpdate -InstallDirectory $install
    Assert-Update ($unknown.Status -eq 'UnknownVersion') 'Unversioned installation was offered an upgrade'
    Assert-Update ($script:MetadataCalls -eq 0) 'Unversioned installation made a redundant network request'
    foreach ($invalid in '0.1', '01.2.3', '0.1.2.0', '0.1.2.03', '0.1.2.65536', '0.1.2.3.4', '0.1.2.', '0.2.0-beta', '0.2.0+build', '1.2.65536', 'v0.2.0', 'garbage') {
        [IO.File]::WriteAllText($versionPath, "[Gesher]`r`nVersion=$invalid`r`n")
        Assert-Update ($null -eq (Get-GesherInstalledVersion -InstallDirectory $install)) "Invalid installed version accepted: $invalid"
    }
    [IO.File]::WriteAllText($versionPath, "[Other]`r`nVersion=0.1.9`r`n")
    Assert-Update ($null -eq (Get-GesherInstalledVersion -InstallDirectory $install)) 'An unrelated INI section supplied the installed version'
    foreach ($invalidIni in "[Gesher]`nVersion=0.1.9`nVersion=0.2.0`n", "[Gesher]`nVersion=0.1.9`n[Gesher]`n", ('#' * 4097)) {
        [IO.File]::WriteAllText($versionPath, $invalidIni)
        Assert-Update ($null -eq (Get-GesherInstalledVersion -InstallDirectory $install)) 'Ambiguous or oversized installed version metadata was accepted'
    }
    [IO.File]::WriteAllText($versionPath, "[Gesher]`r`nVersion=0.1.9`r`n")
    Assert-Update ((Get-GesherInstalledVersion -InstallDirectory $install) -ceq '0.1.9') 'Installed version was not read from the Gesher section'
    [IO.File]::WriteAllText($versionPath, "[Gesher]`r`nVersion=0.2.0.526`r`n")
    Assert-Update ((Get-GesherInstalledVersion -InstallDirectory $install) -ceq '0.2.0.526') 'CI build installed version was not read'
    [IO.File]::WriteAllText($versionPath, "[Gesher]`r`nVersion=0.1.9`r`n")
    $metadata = New-ReleaseMetadata
    $release = ConvertTo-GesherUpdateRelease -Metadata $metadata
    Assert-Update ($release.Version -ceq '0.2.0' -and $release.Tag -ceq 'v0.2.0') 'Stable release identity was not preserved'
    Assert-Update ($release.Sha256 -ceq $script:PayloadHash -and $release.Size -eq $script:Payload.Length) 'Release integrity metadata was not retained'
    Assert-Update ($release.AssetName -ceq 'gesher-setup-0.2.0.exe' -and $release.DownloadUrl -ceq $metadata.assets[0].browser_download_url) 'Wrong installer asset was selected'
    foreach ($tag in 'v0.2.0-beta', 'v0.2.0+build', 'v0.2', 'v0.2.0.0', 'v00.2.0', 'v65536.0.0', '../0.2.0') {
        $bad = New-ReleaseMetadata; $bad.tag_name = $tag
        Assert-InvalidRelease $bad "Non-stable or malformed tag accepted: $tag"
    }
    foreach ($flag in 'draft', 'prerelease') {
        foreach ($value in $true, 'false', 0, $null) {
            $bad = New-ReleaseMetadata; $bad.$flag = $value
            Assert-InvalidRelease $bad "Invalid release flag accepted: $flag=$value"
        }
    }
    foreach ($url in 'http://github.com/gesher-runtime/gesher/releases/tag/v0.2.0',
        'https://github.com/another/repo/releases/tag/v0.2.0',
        'https://github.com/gesher-runtime/gesher/releases/tag/v0.2.0?other=1') {
        $bad = New-ReleaseMetadata; $bad.html_url = $url
        Assert-InvalidRelease $bad 'Unexpected release page URL accepted'
    }
    foreach ($url in 'http://github.com/gesher-runtime/gesher/releases/download/v0.2.0/gesher-setup-0.2.0.exe',
        'https://github.com/another/repo/releases/download/v0.2.0/gesher-setup-0.2.0.exe',
        'https://github.com/gesher-runtime/gesher/releases/download/v0.3.0/gesher-setup-0.2.0.exe',
        'https://github.com/gesher-runtime/gesher/releases/download/v0.2.0/gesher-setup-0.2.0.exe?other=1') {
        $bad = New-ReleaseMetadata; $bad.assets[0].browser_download_url = $url
        Assert-InvalidRelease $bad 'Unexpected asset download URL accepted'
    }
    foreach ($size in 0, -1, 1.5, '31', 2147483649, $null) {
        $bad = New-ReleaseMetadata; $bad.assets[0].size = $size
        Assert-InvalidRelease $bad "Invalid download length accepted: $size"
    }
    foreach ($digest in $null, '', 'sha256:abc', ('sha1:' + $script:PayloadHash), ('sha256:' + ('g' * 64))) {
        $bad = New-ReleaseMetadata; $bad.assets[0].digest = $digest
        Assert-InvalidRelease $bad 'Invalid or missing SHA-256 accepted'
    }
    $bad = New-ReleaseMetadata; $bad.assets = @()
    Assert-InvalidRelease $bad 'Release without an installer accepted'
    $bad = New-ReleaseMetadata; $bad.assets = @($bad.assets[0], $bad.assets[0])
    Assert-InvalidRelease $bad 'Ambiguous duplicate installer assets accepted'
    $bad = New-ReleaseMetadata; $bad.assets[0].name = 'gesher-setup-0.2.0-arm64.exe'
    Assert-InvalidRelease $bad 'An incompatible installer name was used as a fallback'
    # The published checksum list is required release metadata as well.
    Assert-Update ($release.ChecksumsUrl -ceq 'https://github.com/gesher-runtime/gesher/releases/download/v0.2.0/SHA256SUMS.txt' -and
        $release.ChecksumsSize -eq $script:Checksums.Length -and $release.ChecksumsSha256 -ceq (Get-FixtureSha256 $script:Checksums)) 'Checksum list metadata was not retained'
    $bad = New-ReleaseMetadata; $bad.assets = @($bad.assets[0])
    Assert-InvalidRelease $bad 'Release without a published checksum list accepted'
    $bad = New-ReleaseMetadata; $bad.assets = @($bad.assets[0], $bad.assets[1], $bad.assets[1])
    Assert-InvalidRelease $bad 'Ambiguous duplicate checksum lists accepted'
    foreach ($digest in $null, '', 'sha256:abc', ('sha1:' + $script:PayloadHash)) {
        $bad = New-ReleaseMetadata; $bad.assets[1].digest = $digest
        Assert-InvalidRelease $bad 'Checksum list without a valid digest accepted'
    }
    $bad = New-ReleaseMetadata; $bad.assets[1].state = 'starter'
    Assert-InvalidRelease $bad 'Incomplete checksum list upload accepted'
    foreach ($size in 0, 1025, '31', $null) {
        $bad = New-ReleaseMetadata; $bad.assets[1].size = $size
        Assert-InvalidRelease $bad "Invalid checksum list size accepted: $size"
    }
    $bad = New-ReleaseMetadata; $bad.assets[1].browser_download_url = 'https://github.com/another/repo/releases/download/v0.2.0/SHA256SUMS.txt'
    Assert-InvalidRelease $bad 'Checksum list from another repository accepted'
    $roundTrip = Assert-GesherUpdateRelease $release
    Assert-Update ($roundTrip.ChecksumsSha256 -ceq $release.ChecksumsSha256) 'Release revalidation dropped the checksum list'
    # Actual numeric ordering, including the lexical 9-versus-10 trap and rollback refusal.
    foreach ($case in @(
        @{ Installed = '0.1.9'; Latest = '0.1.10'; Status = 'Available' },
        @{ Installed = '0.1.10'; Latest = '0.1.10'; Status = 'Current' },
        @{ Installed = '0.2.0'; Latest = '0.1.10'; Status = 'Current' },
        @{ Installed = '1.0.0'; Latest = '0.65535.65535'; Status = 'Current' },
        # A CI build after a release (X.Y.Z.N) is newer than X.Y.Z and older than the next release.
        @{ Installed = '0.2.0.526'; Latest = '0.2.0'; Status = 'Current' },
        @{ Installed = '0.2.0.526'; Latest = '0.2.1'; Status = 'Available' },
        @{ Installed = '0.1.9.65535'; Latest = '0.1.10'; Status = 'Available' },
        @{ Installed = '0.0.0.640'; Latest = '0.2.0'; Status = 'Available' })) {
        [IO.File]::WriteAllText($versionPath, "[Gesher]`nVersion=$($case.Installed)`n")
        $script:MetadataJson = New-ReleaseMetadata $case.Latest | ConvertTo-Json -Depth 8
        $result = Get-GesherUpdate -InstallDirectory $install
        Assert-Update ($result.Status -ceq $case.Status -and $result.CurrentVersion -ceq $case.Installed) "Version comparison failed: $($case.Installed) to $($case.Latest)"
    }
    [IO.File]::WriteAllText($versionPath, "[Gesher]`nVersion=0.1.9`n")
    $script:MetadataMode = 'missing'
    Assert-Update ((Get-GesherUpdate -InstallDirectory $install).Status -eq 'NoRelease') 'HTTP 404/no latest release was not a normal empty state'
    foreach ($mode in 'forbidden', 'timeout', 'invalid') {
        $script:MetadataMode = $mode
        Assert-UpdateThrows { Get-GesherUpdate -InstallDirectory $install } "Metadata failure reported a usable release: $mode"
    }
    $script:MetadataMode = 'release'
    $script:MetadataJson = New-ReleaseMetadata | ConvertTo-Json -Depth 8
    $cts = [Threading.CancellationTokenSource]::new()
    try {
        $cts.Cancel()
        Assert-UpdateThrows { Get-GesherUpdate -InstallDirectory $install -CancellationToken $cts.Token } 'Cancelled release check succeeded'
    } finally { $cts.Dispose() }
    # Keep unrelated files while cleaning only this attempt's incomplete download.
    $sentinel = Join-Path $downloads 'unrelated.txt'
    [IO.File]::WriteAllText($sentinel, 'keep')
    foreach ($mode in 'partial', 'cancel', 'truncated', 'corrupt') {
        $script:DownloadMode = $mode
        Assert-UpdateThrows { Receive-GesherUpdate -Release $release -DestinationDirectory $downloads } "Failed download was promoted: $mode"
        Assert-Update ([IO.File]::ReadAllText($sentinel) -ceq 'keep') 'Failed download cleanup changed an unrelated file'
        Assert-Update (@(Get-ChildItem -LiteralPath $downloads -Force).Count -eq 1) "Failed download left an executable or temporary directory: $mode"
    }
    $script:DownloadMode = 'complete'
    # A checksum list that disagrees with the installer digest stops the update
    # before any installer byte is downloaded.
    $otherHash = Get-FixtureSha256 ([byte[]]::new(3))
    $checksumCases = @(
        @{ Name = 'other digest'; Bytes = (New-ChecksumBytes -InstallerHash $otherHash) },
        @{ Name = 'missing installer'; Bytes = [Text.Encoding]::ASCII.GetBytes(('0' * 64) + "  gesher-0.2.0-portable.zip`n") },
        @{ Name = 'duplicate installer'; Bytes = [Text.Encoding]::ASCII.GetBytes("$script:PayloadHash  gesher-setup-0.2.0.exe`n$script:PayloadHash  gesher-setup-0.2.0.exe`n") },
        @{ Name = 'malformed'; Bytes = [Text.Encoding]::ASCII.GetBytes("$script:PayloadHash *gesher-setup-0.2.0.exe`n") },
        @{ Name = 'uppercase digest'; Bytes = [Text.Encoding]::ASCII.GetBytes($script:PayloadHash.ToUpperInvariant() + "  gesher-setup-0.2.0.exe`n") })
    foreach ($case in $checksumCases) {
        $script:ChecksumBytes = $case.Bytes
        $listed = Assert-GesherUpdateRelease ([pscustomobject]@{
            Version = $release.Version; Tag = $release.Tag; Url = $release.Url; AssetName = $release.AssetName
            DownloadUrl = $release.DownloadUrl; Size = $release.Size; Sha256 = $release.Sha256
            ChecksumsUrl = $release.ChecksumsUrl; ChecksumsSize = $case.Bytes.Length; ChecksumsSha256 = (Get-FixtureSha256 $case.Bytes) })
        $callsBefore = $script:DownloadCalls
        Assert-Rejected { Receive-GesherUpdate -Release $listed -DestinationDirectory $downloads } 'Digest' "Checksum list accepted: $($case.Name)"
        Assert-Update ($script:DownloadCalls -eq $callsBefore) "Installer was downloaded despite a mismatched checksum list: $($case.Name)"
        Assert-Update (@(Get-ChildItem -LiteralPath $downloads -Force).Count -eq 1) "Rejected checksum list left files: $($case.Name)"
    }
    # The list bytes themselves must match their published digest.
    $script:ChecksumBytes = New-ChecksumBytes -InstallerHash $otherHash
    Assert-Rejected { Receive-GesherUpdate -Release $release -DestinationDirectory $downloads } 'Digest' 'Checksum list that differs from its GitHub digest was accepted'
    $script:ChecksumBytes = $script:Checksums
    $unlisted = Assert-GesherUpdateRelease ([pscustomobject]@{
        Version = $release.Version; Tag = $release.Tag; Url = $release.Url; AssetName = $release.AssetName
        DownloadUrl = $release.DownloadUrl; Size = $release.Size; Sha256 = $release.Sha256 })
    Assert-Rejected { Receive-GesherUpdate -Release $unlisted -DestinationDirectory $downloads } 'Digest' 'Download without a published checksum list was accepted'
    Assert-Update (@(Get-ChildItem -LiteralPath $downloads -Force).Count -eq 1) 'Rejected downloads left files'
    $script:DownloadMode = 'corrupt'
    Assert-Rejected { Receive-GesherUpdate -Release $release -DestinationDirectory $downloads } 'Digest' 'Corrupt installer was not reported as a digest mismatch'
    $script:DownloadMode = 'complete'
    $checksBefore = $script:ChecksumDownloads
    $signaturesBefore = $script:SignatureCalls
    $download = Receive-GesherUpdate -Release $release -DestinationDirectory $downloads
    Assert-Update ($script:ChecksumDownloads -eq $checksBefore + 1) 'Download did not verify the published checksum list'
    Assert-Update ($script:SignatureCalls -eq $signaturesBefore + 1) 'Download did not check the installer publisher'
    Assert-Update (Test-Path -LiteralPath $download.Path -PathType Leaf) 'Verified installer was not promoted to a file'
    Assert-Update ((Get-FileHash -LiteralPath $download.Path -Algorithm SHA256).Hash.ToLowerInvariant() -ceq $script:PayloadHash) 'Promoted installer differs from verified bytes'
    Assert-Update ($script:DownloadUri -ceq $release.DownloadUrl) 'Download used a different asset from the checked release'
    $cts = [Threading.CancellationTokenSource]::new()
    try {
        $cts.Cancel()
        $callsBefore = $script:DownloadCalls
        Assert-UpdateThrows { Receive-GesherUpdate -Release $release -DestinationDirectory $downloads -CancellationToken $cts.Token } 'Pre-cancelled download succeeded'
        Assert-Update ($script:DownloadCalls -eq $callsBefore -and @(Get-ChildItem -LiteralPath $downloads -Force).Count -eq 2) 'Pre-cancelled download started work or left temporary state'
    } finally { $cts.Dispose() }

    $script:InstallerVersion = '0.2.0'
    $process = Start-GesherUpdateInstaller -Download $download -InstallDirectory $install
    try { Assert-Update ($null -ne $process -and $script:ProcessCalls -eq 1) 'Verified installer was not launched exactly once' }
    finally { if ($process) { $process.Dispose() } }
    Assert-Update ($script:StartedInstaller -ceq $download.Path) 'Installer handoff used a different file'
    Assert-Update ($script:StartedArguments -ceq ('/NORESTART /DIR="' + $install + '"')) 'Installer command did not preserve the quoted destination or unexpectedly requested unattended installation'
    Assert-Update ($script:StartedDirectory -ceq $download.Directory) 'Installer working directory differs from the verified download'
    $cts = [Threading.CancellationTokenSource]::new()
    try {
        $cts.Cancel()
        Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install -CancellationToken $cts.Token } 'Pre-cancelled installer handoff succeeded'
        Assert-Update ($script:ProcessCalls -eq 1) 'Cancelled installer was launched'
    } finally { $cts.Dispose() }
    foreach ($alreadyInstalled in '0.2.0', '0.3.0') {
        [IO.File]::WriteAllText($versionPath, "[Gesher]`nVersion=$alreadyInstalled`n")
        Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Installer ignored a changed installed version after downloading'
        Assert-Update ($script:ProcessCalls -eq 1) 'A now-redundant or older installer was launched'
    }
    [IO.File]::WriteAllText($versionPath, "[Gesher]`nVersion=0.1.9`n")
    $script:InstallerVersion = '0.3.0'
    Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Installer ProductVersion mismatch reached process launch'
    Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Digest' 'A ProductVersion mismatch was not a provenance rejection'
    Assert-Update ($script:ProcessCalls -eq 1) 'Wrong-version installer was launched'
    $script:InstallerVersion = '0.2.0.526'
    Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'A CI build installer was accepted as the release installer'
    Assert-Update ($script:ProcessCalls -eq 1) 'CI build installer was launched for a release'
    $script:InstallerVersion = '0.2.0'
    [IO.File]::WriteAllBytes($download.Path, [byte[]]::new($script:Payload.Length))
    Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Modified installer passed the final integrity check'
    Assert-Update ($script:ProcessCalls -eq 1) 'Modified installer was launched'
    [IO.File]::WriteAllBytes($download.Path, $script:Payload[0..4])
    Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Truncated installer passed the final integrity check'
    Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Digest' 'A length mismatch at launch was not a provenance rejection'
    Assert-Update ($script:ProcessCalls -eq 1) 'Truncated installer was launched'
    [IO.File]::WriteAllBytes($download.Path, $script:Payload)
    $script:ProcessFailure = $true
    Assert-UpdateThrows { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Process creation failure was reported as a successful handoff'
    Assert-Update (Test-Path -LiteralPath $download.Path) 'Launch failure removed the validated installer before a retry'
    $script:ProcessFailure = $false

    # Publisher policy. The shipped policy is explicit: no release is signed yet,
    # so no signature is required and no publisher is pinned.
    $shipped = & $productionPolicy
    Assert-Update ((Test-GesherUpdatePolicy $shipped) -and $shipped.SignatureRequired -eq $false -and
        @($shipped.Publishers).Count -eq 0 -and $shipped.RequireTimestamp) 'The shipped update publisher policy changed without updating docs/updates.md'
    $pinnedSubject = 'CN=Gesher Fixture Publisher, O=Gesher Fixture Publisher, L=Fixture City, C=IL'
    $leaf = '1' * 64; $issuer = '2' * 64; $root = 'A' * 64
    function New-Verdict([string] $Status = 'Trusted', [int] $Code = 0, [string] $Subject = 'c=IL, l=Fixture City, o=Gesher Fixture Publisher, cn=Gesher Fixture Publisher',
        [string[]] $Chain = @($leaf, $issuer, $root), [bool] $Timestamped = $true) {
        [pscustomobject]@{ Status = $Status; Code = $Code; Subject = $Subject; ChainSha256 = $Chain; Timestamped = $Timestamped }
    }
    function New-Policy([object[]] $Publishers) { [pscustomobject]@{ SignatureRequired = $true; RequireTimestamp = $true; Publishers = $Publishers } }
    $trusted = New-Verdict
    $launches = $script:ProcessCalls
    # A signature that WinVerifyTrust rejects is never accepted, even before a pin exists.
    foreach ($code in 0x800B0109, 0x800B010C, 0x80096010, 0x800B0110, 0x800B0101) {
        $script:Signature = New-Verdict -Status 'Invalid' -Code $code -Subject $null -Chain @() -Timestamped $false
        Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Signature' ('Invalid signature launched: 0x{0:X8}' -f $code)
    }
    # An unknown revocation status fails closed with its own reason.
    foreach ($code in 0x80092013, 0x800B010E, 0x80092012) {
        $script:Signature = New-Verdict -Status 'RevocationUnknown' -Code $code -Subject $null -Chain @() -Timestamped $false
        Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Revocation' ('Unknown revocation status launched: 0x{0:X8}' -f $code)
    }
    Assert-Update ($script:ProcessCalls -eq $launches) 'An installer with an invalid signature was launched'
    $script:Signature = $trusted
    $process = Start-GesherUpdateInstaller -Download $download -InstallDirectory $install
    Assert-Update ($script:ProcessCalls -eq ++$launches) 'A trusted signature was refused while no publisher is pinned'
    $script:Policy = New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @($root) })
    $process = Start-GesherUpdateInstaller -Download $download -InstallDirectory $install
    Assert-Update ($script:ProcessCalls -eq ++$launches) 'The pinned publisher (renewed certificate, same subject and root) was refused'
    # The pin may name any issuer of the built chain: an alternate chain to
    # another root still matches its pinned issuing CA.
    $script:Policy = New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @(('C' * 64), $issuer) })
    $script:Signature = New-Verdict -Chain @($leaf, $issuer, ('D' * 64))
    $process = Start-GesherUpdateInstaller -Download $download -InstallDirectory $install
    Assert-Update ($script:ProcessCalls -eq ++$launches) 'A pinned issuing CA in an alternate chain was refused'
    $script:Signature = [pscustomobject]@{ Status = 'Unsigned'; Code = 0x800B0100; Subject = $null; ChainSha256 = @(); Timestamped = $false }
    Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Unsigned' 'Unsigned installer launched where a signature is required'
    Assert-Rejected { Receive-GesherUpdate -Release $release -DestinationDirectory $downloads } 'Unsigned' 'Unsigned installer downloaded where a signature is required'
    Assert-Update (@(Get-ChildItem -LiteralPath $downloads -Force).Count -eq 2) 'Rejected unsigned download was kept'
    $script:Policy = New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @($root) })
    foreach ($signature in @(
        (New-Verdict -Subject 'CN=Gesher Fixture Publisher, O=Another Organization, L=Fixture City, C=IL'),
        (New-Verdict -Subject 'CN=Gesher Fixture Publisher'),
        (New-Verdict -Chain @($leaf, ('B' * 64))),
        # The pin never matches the leaf itself: a leaf hash is not a CA pin.
        (New-Verdict -Chain @($root, ('B' * 64))))) {
        $script:Signature = $signature
        Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Publisher' "Foreign publisher launched: $($signature.Subject) $($signature.ChainSha256 -join ',')"
    }
    # A missing or unverified timestamp (WinVerifyTrust result without a valid
    # counter-signature) is not accepted for the pinned publisher.
    $script:Signature = New-Verdict -Timestamped $false
    Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Signature' 'Untimestamped publisher signature launched'
    $script:Signature = $trusted
    foreach ($invalid in @(
        (New-Policy @()),
        (New-Policy @(@{ Subject = $pinnedSubject })),
        (New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @() })),
        (New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @('A' * 40) })),
        (New-Policy @(@{ Subject = $pinnedSubject; CertificateSha256 = @('not a hash') })),
        (New-Policy @(@{ Subject = ''; CertificateSha256 = @($root) })))) {
        Assert-Update (-not (Test-GesherUpdatePolicy $invalid)) 'An unusable publisher policy was considered valid'
        $script:Policy = $invalid
        Assert-Rejected { Start-GesherUpdateInstaller -Download $download -InstallDirectory $install } 'Publisher' 'An unusable publisher policy admitted an installer'
    }
    Assert-Update ($script:ProcessCalls -eq $launches) 'A rejected installer was launched'
    $script:Policy = $null

    # Unknown revocation while downloading: still rejected, but the digest-verified
    # file is kept and handed back, so a retry starts it without downloading again.
    $script:Signature = New-Verdict -Status 'RevocationUnknown' -Code 0x80092013 -Subject $null -Chain @() -Timestamped $false
    $downloadsBefore = $script:DownloadCalls
    $failure = $null
    try { $null = Receive-GesherUpdate -Release $release -DestinationDirectory $downloads } catch { $failure = $_ }
    Assert-Update ((Get-GesherUpdateProvenanceReason $failure) -ceq 'Revocation') 'Unknown revocation during download was not reported as such'
    $staged = $failure.Exception.Data['GesherUpdateDownload']
    Assert-Update ($staged -and (Test-Path -LiteralPath $staged.Path -PathType Leaf) -and $staged.Release.Sha256 -ceq $release.Sha256) 'The digest-verified download was not kept after an unknown revocation status'
    Assert-Update ($script:DownloadCalls -eq $downloadsBefore + 1 -and $script:ProcessCalls -eq $launches) 'An unknown revocation status started the installer'
    Assert-Rejected { Start-GesherUpdateInstaller -Download $staged -InstallDirectory $install } 'Revocation' 'A retry skipped the revocation check'
    $script:Signature = [pscustomobject]@{ Status = 'Unsigned'; Code = 0x800B0100; Subject = $null; ChainSha256 = @(); Timestamped = $false }
    $process = Start-GesherUpdateInstaller -Download $staged -InstallDirectory $install
    Assert-Update ($script:ProcessCalls -eq ++$launches -and $script:DownloadCalls -eq $downloadsBefore + 1) 'The retry downloaded again or did not start the re-verified installer'
    Remove-Item -LiteralPath $staged.Directory -Recurse -Force

    # Reasons are structured data. Text that merely contains a reason token, for
    # example a server-supplied subject or error message, is not a rejection.
    $spoof = 'Gesher update provenance check failed (Publisher): x'
    Assert-Update ($null -eq (Get-GesherUpdateProvenanceReason $spoof)) 'A reason was parsed from message text'
    Assert-Update ($null -eq (Get-GesherUpdateProvenanceReason ([Exception]::new($spoof)))) 'An exception message spoofed a provenance reason'
    $forged = [Exception]::new('x'); $forged.Data['GesherUpdateProvenance'] = 'Trusted'
    Assert-Update ($null -eq (Get-GesherUpdateProvenanceReason $forged)) 'An unknown reason value was accepted'
    $wrapped = [Management.Automation.MethodInvocationException]::new('Exception calling "EndInvoke"', (New-GesherUpdateProvenanceError 'Publisher' 'x'))
    Assert-Update ((Get-GesherUpdateProvenanceReason $wrapped) -ceq 'Publisher') 'Provenance reason was lost inside a runspace exception'
    try { throw (New-GesherUpdateProvenanceError 'Digest' 'x') } catch { $record = $_ }
    Assert-Update ((Get-GesherUpdateProvenanceReason $record) -ceq 'Digest') 'Provenance reason was lost in an ErrorRecord'
    Assert-Update ($null -eq (Get-GesherUpdateProvenanceReason 'Connection reset')) 'An ordinary failure was reported as a provenance rejection'
    Assert-UpdateThrows { New-GesherUpdateProvenanceError 'Other' 'x' } 'An unknown rejection reason could be created'
    $state = Join-Path $work 'update state'
    $preferences = Get-GesherUpdatePreferences -StateDirectory $state
    Assert-Update ($preferences.AutomaticChecks -is [bool] -and $preferences.AutomaticChecks) 'New installation did not enable automatic checks'
    $now = [DateTime]::SpecifyKind([DateTime]'2026-11-14T12:00:00', [DateTimeKind]::Utc)
    Assert-Update (Test-GesherUpdateCheckDue -Preferences $preferences -Now $now) 'First automatic check was suppressed'
    $preferences.AutomaticChecks = $false
    $preferences.LastCheckUtc = $now.ToString('o')
    Save-GesherUpdatePreferences -StateDirectory $state -Preferences $preferences
    $loaded = Get-GesherUpdatePreferences -StateDirectory $state
    Assert-Update (-not $loaded.AutomaticChecks -and $loaded.LastCheckUtc -and [DateTimeOffset] $loaded.LastCheckUtc -eq [DateTimeOffset] $preferences.LastCheckUtc) 'Update preferences did not persist'
    Assert-Update (-not (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now.AddDays(2))) 'Disabled automatic checks were scheduled'
    $loaded.AutomaticChecks = $true
    Assert-Update (-not (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now.AddHours(23))) 'Automatic check ignored the daily interval'
    Assert-Update (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now.AddHours(24)) 'Daily check was suppressed after the interval'
    Assert-Update (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now.AddDays(-2)) 'A future timestamp suppressed checks after a clock correction'
    $loaded.LastCheckUtc = 'not a date'
    Assert-Update (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now) 'Malformed timestamp permanently suppressed checks'
    $stateFile = Join-Path $state 'update-settings.json'
    [IO.File]::WriteAllText($stateFile, '{invalid JSON')
    $loaded = Get-GesherUpdatePreferences -StateDirectory $state
    Assert-Update ($loaded.AutomaticChecks -and (Test-GesherUpdateCheckDue -Preferences $loaded -Now $now)) 'Corrupt preferences did not recover to enabled checks'
    [IO.File]::WriteAllText($stateFile, '{"AutomaticChecks":"false","LastCheckUtc":null}')
    $loaded = Get-GesherUpdatePreferences -StateDirectory $state
    Assert-Update ($loaded.AutomaticChecks -is [bool] -and $loaded.AutomaticChecks) 'A string was accepted as a persisted boolean preference'
    Save-GesherUpdatePreferences -StateDirectory $state -Preferences ([PSCustomObject]@{ AutomaticChecks = $false; LastCheckUtc = $null })
    Assert-Update (-not (Get-GesherUpdatePreferences -StateDirectory $state).AutomaticChecks) 'Atomic replacement did not update existing settings'
    $saved = [IO.File]::ReadAllText($stateFile)
    Assert-UpdateThrows { Save-GesherUpdatePreferences -StateDirectory $state -Preferences ([PSCustomObject]@{ AutomaticChecks = 'false'; LastCheckUtc = $null }) } 'Invalid preference type was written'
    Assert-Update ([IO.File]::ReadAllText($stateFile) -ceq $saved) 'Rejected preference write changed the existing setting'
    Assert-Update (@(Get-ChildItem -LiteralPath $state -Force).Count -eq 1) 'Preference persistence left temporary files'
    "PASS: GitHub release updater contracts ($script:Checks checks)"
} finally {
    $parent = [IO.Path]::GetFullPath((Split-Path $work)).TrimEnd([IO.Path]::DirectorySeparatorChar)
    if ($parent -ne $tempRoot.TrimEnd([IO.Path]::DirectorySeparatorChar)) { throw 'Unexpected updater test cleanup path' }
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
