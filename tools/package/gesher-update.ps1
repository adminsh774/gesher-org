# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# This fork (adminsh774/gesher-org) publishes its own releases, so every update URL
# and the redirect allow-list name this repository rather than gesher-runtime/gesher.
# Dot-source safe: definitions only. The control panel runs network work in a
# separate runspace; reading preferences or a version never loads the transport.

function ConvertTo-GesherStableVersion([object] $Value, [switch] $AllowTagPrefix) {
    if ($Value -isnot [string]) { return $null }
    $pattern = if ($AllowTagPrefix) { '\Av?(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\z' } else { '\A(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\z' }
    $match = [regex]::Match($Value, $pattern, [Text.RegularExpressions.RegexOptions]::CultureInvariant)
    if (-not $match.Success) { return $null }
    $parts = @()
    foreach ($group in $match.Groups | Select-Object -Skip 1) {
        $part = 0
        if (-not [int]::TryParse($group.Value, [ref] $part) -or $part -gt 65535) { return $null }
        $parts += $part.ToString([Globalization.CultureInfo]::InvariantCulture)
    }
    return $parts -join '.'
}

# Installed and installer versions: a release (X.Y.Z) or a CI build after the
# latest release (X.Y.Z.N). [version] orders X.Y.Z below every X.Y.Z.N and
# every X.Y.Z.N below the next release. Release tags remain strictly X.Y.Z.
function ConvertTo-GesherBuildVersion([object] $Value) {
    if ($Value -isnot [string]) { return $null }
    $match = [regex]::Match($Value, '\A([^.]+\.[^.]+\.[^.]+)(?:\.([1-9][0-9]*))?\z',
        [Text.RegularExpressions.RegexOptions]::CultureInvariant)
    if (-not $match.Success) { return $null }
    $release = ConvertTo-GesherStableVersion $match.Groups[1].Value
    if (-not $release) { return $null }
    if (-not $match.Groups[2].Success) { return $release }
    $build = 0
    if (-not [int]::TryParse($match.Groups[2].Value, [ref] $build) -or $build -gt 65535) { return $null }
    return $release + '.' + $build.ToString([Globalization.CultureInfo]::InvariantCulture)
}

function Get-GesherInstalledVersion([string] $InstallDirectory) {
    try {
        $path = Join-Path $InstallDirectory 'gesher-version.ini'
        $file = Get-Item -LiteralPath $path -Force -ErrorAction Stop
        if ($file.PSIsContainer -or $file.Length -gt 4096) { return $null }
        $section = ''
        $found = $null
        $sections = 0
        foreach ($line in [IO.File]::ReadAllLines($file.FullName)) {
            $text = $line.Trim()
            if (-not $text -or $text.StartsWith(';') -or $text.StartsWith('#')) { continue }
            if ($text -match '^\[([^\]]+)\]$') {
                $section = $Matches[1]
                if ($section -ceq 'Gesher') { $sections++ }
                continue
            }
            if ($section -ceq 'Gesher' -and $text -match '^Version\s*=(.*)$') {
                if ($null -ne $found) { return $null }
                $found = $Matches[1].Trim()
            }
        }
        if ($sections -ne 1) { return $null }
        return ConvertTo-GesherBuildVersion $found
    } catch { return $null }
}

# A rejected update carries one of these reasons as structured exception data
# (Exception.Data['GesherUpdateProvenance']); the message is for people only and
# is never parsed, because it can contain server-supplied text:
#   Digest     - bytes, length or version differ from the release's published
#                digests, checksum list or metadata
#   Signature  - an Authenticode signature is present but fails WinVerifyTrust,
#                or a pinned publisher's signature has no valid timestamp
#   Revocation - the signature's revocation status could not be obtained
#   Publisher  - a valid signature from a publisher other than the pinned one,
#                or an unusable installed policy
#   Unsigned   - no signature although the installed policy requires one
function New-GesherUpdateProvenanceError([string] $Reason, [string] $Detail) {
    if (@('Digest', 'Signature', 'Revocation', 'Publisher', 'Unsigned') -cnotcontains $Reason) { throw 'Unknown update rejection reason.' }
    $exception = [IO.InvalidDataException]::new("Gesher update provenance check failed ($Reason): $Detail")
    $exception.Data['GesherUpdateProvenance'] = $Reason
    return $exception
}

# Finds the provenance exception in an ErrorRecord or exception, including one
# wrapped by a runspace (EndInvoke) or by PowerShell's own error records.
function Get-GesherUpdateProvenanceException([object] $Failure) {
    $pending = [Collections.Generic.Queue[object]]::new()
    if ($null -ne $Failure) { $pending.Enqueue($Failure) }
    for ($visited = 0; $pending.Count -and $visited -lt 32; $visited++) {
        $item = $pending.Dequeue()
        if ($item -is [Management.Automation.ErrorRecord]) {
            if ($item.Exception) { $pending.Enqueue($item.Exception) }
            continue
        }
        if ($item -isnot [Exception]) { continue }
        $reason = $item.Data['GesherUpdateProvenance']
        if ($reason -is [string] -and @('Digest', 'Signature', 'Revocation', 'Publisher', 'Unsigned') -ccontains $reason) { return $item }
        if ($item -is [Management.Automation.IContainsErrorRecord] -and $item.ErrorRecord -and $item.ErrorRecord.Exception -and
            -not [object]::ReferenceEquals($item.ErrorRecord.Exception, $item)) { $pending.Enqueue($item.ErrorRecord.Exception) }
        if ($item.InnerException) { $pending.Enqueue($item.InnerException) }
    }
    return $null
}

function Get-GesherUpdateProvenanceReason([object] $Failure) {
    $exception = Get-GesherUpdateProvenanceException $Failure
    if ($exception) { return [string]$exception.Data['GesherUpdateProvenance'] }
    return $null
}

function Assert-GesherUpdateRelease([object] $Release) {
    $version = ConvertTo-GesherStableVersion $Release.Version
    $tagVersion = ConvertTo-GesherStableVersion $Release.Tag -AllowTagPrefix
    if (-not $version -or $version -cne $tagVersion) { throw 'Invalid Gesher release version.' }
    $assetName = "gesher-setup-$version.exe"
    $releaseUrl = "https://github.com/adminsh774/gesher-org/releases/tag/$($Release.Tag)"
    $downloadUrl = "https://github.com/adminsh774/gesher-org/releases/download/$($Release.Tag)/$assetName"
    if ($Release.AssetName -isnot [string] -or $Release.Url -isnot [string] -or $Release.DownloadUrl -isnot [string] -or
        $Release.AssetName -cne $assetName -or $Release.Url -cne $releaseUrl -or $Release.DownloadUrl -cne $downloadUrl) {
        throw 'The release does not contain the expected official Gesher installer.'
    }
    if (($Release.Size -isnot [int] -and $Release.Size -isnot [long]) -or $Release.Size -le 0 -or $Release.Size -gt 2147483648) {
        throw 'Invalid Gesher installer size.'
    }
    if ($Release.Sha256 -isnot [string] -or $Release.Sha256 -cnotmatch '\A[0-9a-fA-F]{64}\z') {
        throw 'The Gesher installer has no valid SHA-256 digest.'
    }
    $checked = [pscustomobject]@{
        Version = $version; Tag = $Release.Tag; Url = $releaseUrl
        AssetName = $assetName; DownloadUrl = $downloadUrl
        Size = [long] $Release.Size; Sha256 = $Release.Sha256.ToLowerInvariant()
        ChecksumsUrl = $null; ChecksumsSize = $null; ChecksumsSha256 = $null
    }
    # The release's published SHA256SUMS.txt (written by CI and verified by the
    # release publisher, which accepts at most 1024 bytes for it). Receive-GesherUpdate requires it; when present it must
    # be the official asset of the same tag.
    $hasChecksums = $Release.PSObject.Properties['ChecksumsUrl'] -and $null -ne $Release.ChecksumsUrl
    if ($hasChecksums) {
        $checksumsUrl = "https://github.com/adminsh774/gesher-org/releases/download/$($Release.Tag)/SHA256SUMS.txt"
        if ($Release.ChecksumsUrl -isnot [string] -or $Release.ChecksumsUrl -cne $checksumsUrl) {
            throw 'The release does not contain the expected official checksum list.'
        }
        if (($Release.ChecksumsSize -isnot [int] -and $Release.ChecksumsSize -isnot [long]) -or
            $Release.ChecksumsSize -le 0 -or $Release.ChecksumsSize -gt 1024) {
            throw 'Invalid Gesher checksum list size.'
        }
        if ($Release.ChecksumsSha256 -isnot [string] -or $Release.ChecksumsSha256 -cnotmatch '\A[0-9a-fA-F]{64}\z') {
            throw 'The Gesher checksum list has no valid SHA-256 digest.'
        }
        $checked.ChecksumsUrl = $checksumsUrl
        $checked.ChecksumsSize = [long] $Release.ChecksumsSize
        $checked.ChecksumsSha256 = $Release.ChecksumsSha256.ToLowerInvariant()
    }
    return $checked
}

function ConvertTo-GesherUpdateRelease([object] $Metadata) {
    if ($null -eq $Metadata -or $Metadata -is [array] -or
        $Metadata.draft -isnot [bool] -or $Metadata.prerelease -isnot [bool] -or
        $Metadata.draft -or $Metadata.prerelease) {
        throw 'The update response is not a published stable release.'
    }
    $version = ConvertTo-GesherStableVersion $Metadata.tag_name -AllowTagPrefix
    if (-not $version) { throw 'The release tag is not a supported stable version.' }
    $assetName = "gesher-setup-$version.exe"
    if ($Metadata.assets -isnot [array]) { throw 'The release assets are malformed.' }
    $assets = @($Metadata.assets | Where-Object { $_.name -ceq $assetName })
    if ($assets.Count -ne 1) { throw 'The release must contain exactly one matching Gesher installer.' }
    $asset = $assets[0]
    if ($asset.state -isnot [string] -or $asset.state -cne 'uploaded' -or $asset.digest -isnot [string] -or
        $asset.digest -cnotmatch '\Asha256:[0-9a-fA-F]{64}\z') {
        throw 'The published Gesher installer is incomplete or has no SHA-256 digest.'
    }
    $sums = @($Metadata.assets | Where-Object { $_.name -ceq 'SHA256SUMS.txt' })
    if ($sums.Count -ne 1) { throw 'The release must contain exactly one published checksum list.' }
    $sum = $sums[0]
    if ($sum.state -isnot [string] -or $sum.state -cne 'uploaded' -or $sum.digest -isnot [string] -or
        $sum.digest -cnotmatch '\Asha256:[0-9a-fA-F]{64}\z') {
        throw 'The published checksum list is incomplete or has no SHA-256 digest.'
    }
    return Assert-GesherUpdateRelease ([pscustomobject]@{
        Version = $version; Tag = $Metadata.tag_name; Url = $Metadata.html_url
        AssetName = $asset.name; DownloadUrl = $asset.browser_download_url
        Size = $asset.size; Sha256 = $asset.digest.Substring(7)
        ChecksumsUrl = $sum.browser_download_url; ChecksumsSize = $sum.size; ChecksumsSha256 = $sum.digest.Substring(7)
    })
}

function Initialize-GesherUpdateTransport {
    if ($PSVersionTable.PSEdition -eq 'Desktop') {
        # Windows PowerShell can target old Framework TLS defaults even when a
        # newer Framework is installed. Upgrade only a legacy-only process
        # selection; retain OS defaults (0) and explicit modern selections.
        # Setting 0 here is not sufficient on old-target Framework hosts whose
        # cached compatibility switch disallows system-default TLS versions.
        $protocol = [Net.ServicePointManager]::SecurityProtocol
        $legacy = [int][Net.SecurityProtocolType]::Ssl3 -bor
                  [int][Net.SecurityProtocolType]::Tls -bor [int][Net.SecurityProtocolType]::Tls11
        if ([int]$protocol -ne 0 -and ([int]$protocol -band (-bnot $legacy)) -eq 0) {
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        }
    }
    if ('Gesher.Updates.Transport' -as [type]) { return }
    $compiler = @{ ErrorAction = 'Stop' }
    if ($PSVersionTable.PSEdition -eq 'Desktop') { $compiler.ReferencedAssemblies = @('System.Net.Http') }
    Add-Type @compiler -TypeDefinition @'
using System;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Text;
using System.Threading;

namespace Gesher.Updates {
    public static class Transport {
        const string Latest = "https://api.github.com/repos/adminsh774/gesher-org/releases/latest";
        const int JsonLimit = 1024 * 1024;

        static HttpClient CreateClient() {
            var handler = new HttpClientHandler();
            handler.AllowAutoRedirect = false;
            handler.UseProxy = true;
            handler.Proxy = WebRequest.DefaultWebProxy;
            // Certificate validation and proxy behavior remain the Windows defaults.
            var client = new HttpClient(handler);
            client.Timeout = Timeout.InfiniteTimeSpan;
            client.DefaultRequestHeaders.UserAgent.ParseAdd("Gesher-Updater/1.0");
            return client;
        }

        static void ValidateUri(Uri uri, bool metadata) {
            if (!uri.IsAbsoluteUri || uri.Scheme != "https" || !uri.IsDefaultPort ||
                uri.UserInfo.Length != 0 || uri.Fragment.Length != 0)
                throw new InvalidDataException("An update URL is not an approved HTTPS endpoint.");
            if (metadata) {
                if (uri.AbsoluteUri != Latest)
                    throw new InvalidDataException("The release API redirected outside the official repository.");
                return;
            }
            string host = uri.DnsSafeHost;
            if (host == "github.com") {
                if (!uri.AbsolutePath.StartsWith("/adminsh774/gesher-org/releases/download/", StringComparison.Ordinal) || uri.Query.Length != 0)
                    throw new InvalidDataException("The installer URL is not in the official repository.");
            } else if (host != "release-assets.githubusercontent.com" &&
                       host != "objects.githubusercontent.com" &&
                       host != "github-releases.githubusercontent.com") {
                throw new InvalidDataException("The installer redirected to an unapproved download host.");
            }
        }

        static HttpResponseMessage Send(HttpClient client, Uri uri, bool metadata, CancellationToken token) {
            for (int hop = 0; hop < 6; hop++) {
                ValidateUri(uri, metadata);
                HttpResponseMessage response;
                using (var request = new HttpRequestMessage(HttpMethod.Get, uri)) {
                    if (metadata) {
                        request.Headers.TryAddWithoutValidation("Accept", "application/vnd.github+json");
                        request.Headers.TryAddWithoutValidation("X-GitHub-Api-Version", "2022-11-28");
                    }
                    response = client.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, token).GetAwaiter().GetResult();
                }
                int code = (int)response.StatusCode;
                if (code != 301 && code != 302 && code != 303 && code != 307 && code != 308) return response;
                using (response) {
                    if (response.Headers.Location == null)
                        throw new InvalidDataException("The update response has an empty redirect.");
                    uri = new Uri(uri, response.Headers.Location);
                }
            }
            throw new InvalidDataException("The update response has too many redirects.");
        }

        public static string ReadRelease(CancellationToken cancellation) {
            using (var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation))
            using (var client = CreateClient()) {
                deadline.CancelAfter(TimeSpan.FromSeconds(30));
                using (var response = Send(client, new Uri(Latest), true, deadline.Token))
                using (deadline.Token.Register(() => response.Dispose())) {
                    if (response.StatusCode == HttpStatusCode.NotFound) return null;
                    response.EnsureSuccessStatusCode();
                    if (response.Content.Headers.ContentLength > JsonLimit)
                        throw new InvalidDataException("The release response is too large.");
                    using (var input = response.Content.ReadAsStreamAsync().GetAwaiter().GetResult())
                    using (var output = new MemoryStream()) {
                        byte[] buffer = new byte[16384];
                        int count;
                        while ((count = input.ReadAsync(buffer, 0, buffer.Length, deadline.Token).GetAwaiter().GetResult()) != 0) {
                            if (output.Length + count > JsonLimit)
                                throw new InvalidDataException("The release response is too large.");
                            output.Write(buffer, 0, count);
                        }
                        deadline.Token.ThrowIfCancellationRequested();
                        return new UTF8Encoding(false, true).GetString(output.ToArray());
                    }
                }
            }
        }

        public static void Download(string address, string path, long expectedSize, CancellationToken cancellation) {
            if (expectedSize <= 0 || expectedSize > 2147483648L)
                throw new InvalidDataException("Invalid installer size.");
            using (var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation))
            using (var client = CreateClient()) {
                deadline.CancelAfter(TimeSpan.FromMinutes(10));
                using (var response = Send(client, new Uri(address), false, deadline.Token))
                using (deadline.Token.Register(() => response.Dispose())) {
                    response.EnsureSuccessStatusCode();
                    if (response.Content.Headers.ContentLength.HasValue && response.Content.Headers.ContentLength.Value != expectedSize)
                        throw new InvalidDataException("The installer length differs from the release metadata.");
                    using (var input = response.Content.ReadAsStreamAsync().GetAwaiter().GetResult())
                    using (var output = new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.None)) {
                        byte[] buffer = new byte[65536];
                        long received = 0;
                        int count;
                        while ((count = input.ReadAsync(buffer, 0, buffer.Length, deadline.Token).GetAwaiter().GetResult()) != 0) {
                            received += count;
                            if (received > expectedSize)
                                throw new InvalidDataException("The installer is larger than its release metadata.");
                            output.Write(buffer, 0, count);
                        }
                        deadline.Token.ThrowIfCancellationRequested();
                        if (received != expectedSize)
                            throw new InvalidDataException("The installer download is incomplete.");
                        output.Flush(true);
                    }
                }
            }
        }
    }
}
'@
}

function Invoke-GesherUpdateMetadataRequest([Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    Initialize-GesherUpdateTransport
    return [Gesher.Updates.Transport]::ReadRelease($CancellationToken)
}

function Get-GesherUpdate([string] $InstallDirectory, [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    $CancellationToken.ThrowIfCancellationRequested()
    $current = Get-GesherInstalledVersion -InstallDirectory $InstallDirectory
    if (-not $current) { return [pscustomobject]@{ Status = 'UnknownVersion'; CurrentVersion = $null; Release = $null } }
    $json = Invoke-GesherUpdateMetadataRequest -CancellationToken $CancellationToken
    $CancellationToken.ThrowIfCancellationRequested()
    if ($null -eq $json) { return [pscustomobject]@{ Status = 'NoRelease'; CurrentVersion = $current; Release = $null } }
    $release = ConvertTo-GesherUpdateRelease -Metadata (ConvertFrom-Json -InputObject $json -ErrorAction Stop)
    $status = if ([version] $release.Version -gt [version] $current) { 'Available' } else { 'Current' }
    return [pscustomobject]@{ Status = $status; CurrentVersion = $current; Release = $release }
}

function Invoke-GesherUpdateDownload([string] $Uri, [string] $Path, [long] $ExpectedSize,
    [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    Initialize-GesherUpdateTransport
    [Gesher.Updates.Transport]::Download($Uri, $Path, $ExpectedSize, $CancellationToken)
}

function ConvertTo-GesherInstallerVersion([object] $Value) {
    if ($Value -isnot [string]) { return $null }
    # Inno Setup pads its fixed-size textual version resource with ASCII spaces.
    # Remove only that trailing padding; all release version rules still apply.
    return ConvertTo-GesherBuildVersion -Value $Value.TrimEnd([char]0x20)
}

function Get-GesherUpdateInstallerVersion([string] $Path) {
    if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Gesher installers require Windows.' }
    return ConvertTo-GesherInstallerVersion -Value ([Diagnostics.FileVersionInfo]::GetVersionInfo($Path).ProductVersion)
}

function Assert-GesherUpdateInstaller([string] $Path, [object] $Release, [IO.Stream] $Stream,
    [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    if ($Stream.Length -ne $Release.Size) { throw (New-GesherUpdateProvenanceError 'Digest' 'The installer length differs from the release metadata.') }
    $Stream.Position = 0
    $hash = [Security.Cryptography.SHA256]::Create()
    try {
        $buffer = New-Object byte[] 65536
        while (($count = $Stream.Read($buffer, 0, $buffer.Length)) -gt 0) {
            $CancellationToken.ThrowIfCancellationRequested()
            $null = $hash.TransformBlock($buffer, 0, $count, $buffer, 0)
        }
        $CancellationToken.ThrowIfCancellationRequested()
        $null = $hash.TransformFinalBlock($buffer, 0, 0)
        $digest = [BitConverter]::ToString($hash.Hash).Replace('-', '').ToLowerInvariant()
    } finally { $hash.Dispose() }
    if ($digest -cne $Release.Sha256) { throw (New-GesherUpdateProvenanceError 'Digest' 'The installer SHA-256 digest does not match the release.') }
    $productVersion = Get-GesherUpdateInstallerVersion -Path $Path
    if ($productVersion -cne $Release.Version) { throw (New-GesherUpdateProvenanceError 'Digest' 'The installer product version does not match the release.') }
    $CancellationToken.ThrowIfCancellationRequested()
    Assert-GesherUpdatePublisher -Path $Path -Stream $Stream
}

# SHA256SUMS.txt is produced by CI next to the installer and checked by the
# release publisher against the tested bytes. Its own GitHub digest must match,
# and it must list this installer, once, with the digest the installer has.
function Assert-GesherUpdateChecksums([object] $Release, [string] $Directory,
    [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    if (-not $Release.ChecksumsUrl) {
        throw (New-GesherUpdateProvenanceError 'Digest' 'The release has no published checksum list.')
    }
    $path = Join-Path $Directory 'SHA256SUMS.txt.partial'
    try {
        Invoke-GesherUpdateDownload -Uri $Release.ChecksumsUrl -Path $path -ExpectedSize $Release.ChecksumsSize -CancellationToken $CancellationToken
        $CancellationToken.ThrowIfCancellationRequested()
        $bytes = [IO.File]::ReadAllBytes($path)
    } finally { if ([IO.File]::Exists($path)) { [IO.File]::Delete($path) } }
    if ($bytes.Length -ne $Release.ChecksumsSize) { throw (New-GesherUpdateProvenanceError 'Digest' 'The checksum list length differs from the release metadata.') }
    $hash = [Security.Cryptography.SHA256]::Create()
    try { $digest = [BitConverter]::ToString($hash.ComputeHash($bytes)).Replace('-', '').ToLowerInvariant() }
    finally { $hash.Dispose() }
    if ($digest -cne $Release.ChecksumsSha256) { throw (New-GesherUpdateProvenanceError 'Digest' 'The checksum list differs from its published digest.') }
    try { $text = [Text.UTF8Encoding]::new($false, $true).GetString($bytes) }
    catch { throw (New-GesherUpdateProvenanceError 'Digest' 'The checksum list is not valid text.') }
    $listed = @()
    foreach ($line in ($text -split "`r?`n")) {
        if ($line.Length -eq 0) { continue }
        $entry = [regex]::Match($line, '\A([0-9a-f]{64})  ([A-Za-z0-9._-]+)\z', [Text.RegularExpressions.RegexOptions]::CultureInvariant)
        if (-not $entry.Success) { throw (New-GesherUpdateProvenanceError 'Digest' 'The checksum list is malformed.') }
        if ($entry.Groups[2].Value -ceq $Release.AssetName) { $listed += $entry.Groups[1].Value }
    }
    if ($listed.Count -ne 1 -or $listed[0] -cne $Release.Sha256) {
        throw (New-GesherUpdateProvenanceError 'Digest' 'The published checksum list does not match the installer digest.')
    }
}

# Update publisher policy. This is the policy of the installed Gesher, never of
# the downloaded release, so a release cannot weaken the check that admits it.
#
# By maintainer decision (2026-11-29, docs/updates.md) official releases are
# not Authenticode-signed and publisher verification is not required, so it is
# not enforced: SignatureRequired is false and no publisher is pinned. The
# shipped protection is the integrity checks above (size, digest, checksum list,
# version), which compare against metadata from the same release and do not
# prove who published it. An installer that carries a signature must still pass
# WinVerifyTrust.
#
# If the decision changes: the policy of release N is applied by the updater of
# release N-1, and N's policy governs N+1, so the first signed release may ship
# its publisher pin and SignatureRequired = $true together, provided every later
# release is signed. A pin without SignatureRequired protects nothing: an
# attacker can strip the signature.
#
# A publisher entry pins the signing certificate's subject distinguished name
# (all RDNs, compared as a set, case-insensitive), which a CA keeps across
# renewal of the same publisher's certificate, AND at least one SHA-256
# certificate hash of an issuing CA or root (CertificateSha256), matched
# against every non-leaf certificate of the chain Windows built. A leaf hash is
# deliberately not pinned: it changes on every renewal.
function Get-GesherUpdatePublisherPolicy {
    return [pscustomobject]@{
        SignatureRequired = $false
        RequireTimestamp = $true
        Publishers = @()
    }
}

function ConvertTo-GesherDistinguishedNameKey([string] $Name) {
    if ([string]::IsNullOrWhiteSpace($Name)) { return $null }
    try {
        $decoded = [Security.Cryptography.X509Certificates.X500DistinguishedName]::new($Name).Decode(
            [Security.Cryptography.X509Certificates.X500DistinguishedNameFlags]::UseNewLines)
    } catch { return $null }
    $parts = @($decoded -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ } |
        ForEach-Object { $_.ToUpperInvariant() } | Sort-Object)
    if (-not $parts.Count) { return $null }
    return $parts -join "`n"
}

function Test-GesherUpdatePolicy([object] $Policy) {
    if ($Policy.SignatureRequired -isnot [bool] -or $Policy.RequireTimestamp -isnot [bool]) { return $false }
    foreach ($publisher in @($Policy.Publishers)) {
        if (-not (ConvertTo-GesherDistinguishedNameKey $publisher.Subject)) { return $false }
        # A subject alone could be obtained from another CA: a CA pin is mandatory.
        $pins = @($publisher.CertificateSha256 | Where-Object { $null -ne $_ })
        if (-not $pins.Count) { return $false }
        foreach ($pin in $pins) {
            if ($pin -isnot [string] -or $pin -cnotmatch '\A[0-9A-F]{64}\z') { return $false }
        }
    }
    # A required signature with no expected publisher would admit nothing.
    return -not ($Policy.SignatureRequired -and @($Policy.Publishers).Count -eq 0)
}

# The Authenticode verdict for the exact open handle that is later executed.
# Returns Status Unsigned, Invalid, RevocationUnknown or Trusted, the
# WinVerifyTrust result, and for the primary signer only: its subject, the chain
# (leaf first) as SHA-1 thumbprints and SHA-256 hashes, and whether it carries a
# verified timestamp. Nested (secondary) signatures are never evaluated.
function Get-GesherUpdateSignature([string] $Path, [IO.FileStream] $Stream) {
    if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Gesher installers require Windows.' }
    Initialize-GesherUpdateAuthenticode
    return [Gesher.Updates.Authenticode]::Verify($Path, $Stream.SafeFileHandle)
}

function Assert-GesherUpdatePublisher([string] $Path, [IO.Stream] $Stream) {
    $policy = Get-GesherUpdatePublisherPolicy
    if (-not (Test-GesherUpdatePolicy $policy)) { throw (New-GesherUpdateProvenanceError 'Publisher' 'The installed update publisher policy is invalid.') }
    $signature = Get-GesherUpdateSignature -Path $Path -Stream $Stream
    $code = '0x{0:X8}' -f [int]$signature.Code
    switch ($signature.Status) {
        'Unsigned' {
            if ($policy.SignatureRequired) { throw (New-GesherUpdateProvenanceError 'Unsigned' "The installer has no Authenticode signature ($code).") }
            return
        }
        'Trusted' { }
        # Fail closed, but distinctly: the network or a filter may block the
        # CRL/OCSP endpoints. There is no cached-revocation fallback; official
        # releases are unsigned by decision, so this concerns only an installer
        # that carries a signature anyway.
        'RevocationUnknown' { throw (New-GesherUpdateProvenanceError 'Revocation' "The revocation status of the installer's signature could not be checked ($code).") }
        default { throw (New-GesherUpdateProvenanceError 'Signature' "The installer's Authenticode signature is not trusted ($code).") }
    }
    $publishers = @($policy.Publishers)
    # No pinned publisher yet: the signature is valid but identifies no one in
    # particular. This is not publisher verification; only integrity was checked.
    if (-not $publishers.Count) { return }
    $subject = ConvertTo-GesherDistinguishedNameKey $signature.Subject
    # Issuers and root of the primary signer's chain (leaf excluded), as built by
    # Windows; any of them may carry the pin, so alternate chains still match.
    $issuers = @($signature.ChainSha256 | Select-Object -Skip 1 | ForEach-Object { ([string]$_).ToUpperInvariant() })
    foreach ($publisher in $publishers) {
        if ($subject -cne (ConvertTo-GesherDistinguishedNameKey $publisher.Subject)) { continue }
        $pins = @($publisher.CertificateSha256 | Where-Object { $null -ne $_ })
        if (-not @($pins | Where-Object { $issuers -ccontains $_ }).Count) { continue }
        if ($policy.RequireTimestamp -and -not $signature.Timestamped) {
            throw (New-GesherUpdateProvenanceError 'Signature' 'The publisher signature has no trusted timestamp.')
        }
        return
    }
    throw (New-GesherUpdateProvenanceError 'Publisher' "The installer is signed by an unexpected publisher: $($signature.Subject)")
}

function Initialize-GesherUpdateAuthenticode {
    if ('Gesher.Updates.Authenticode' -as [type]) { return }
    Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Security.Cryptography.X509Certificates;
using Microsoft.Win32.SafeHandles;

namespace Gesher.Updates {
    public sealed class SignatureResult {
        public string Status;
        public int Code;
        public string Subject;
        public string[] ChainThumbprints;
        public string[] ChainSha256;
        public bool Timestamped;
        public int TimestampError;
    }

    public static class Authenticode {
        // WINTRUST_ACTION_GENERIC_VERIFY_V2: Authenticode policy, which also
        // requires the code-signing EKU throughout the chain.
        static Guid GenericVerifyV2 = new Guid("00AAC56B-CD44-11d0-8CC2-00C04FC295EE");
        const uint WTD_UI_NONE = 2;
        const uint WTD_REVOKE_WHOLECHAIN = 1;
        const uint WTD_CHOICE_FILE = 1;
        const uint WTD_STATEACTION_VERIFY = 1;
        const uint WTD_STATEACTION_CLOSE = 2;
        const uint WTD_REVOCATION_CHECK_CHAIN = 0x40;
        const uint WTD_DISABLE_MD2_MD4 = 0x2000;
        const int TRUST_E_NOSIGNATURE = unchecked((int)0x800B0100);
        const int TRUST_E_SUBJECT_FORM_UNKNOWN = unchecked((int)0x800B0003);
        const int TRUST_E_PROVIDER_UNKNOWN = unchecked((int)0x800B0001);
        const int CRYPT_E_NO_REVOCATION_CHECK = unchecked((int)0x80092012);
        const int CRYPT_E_REVOCATION_OFFLINE = unchecked((int)0x80092013);
        const int CERT_E_REVOCATION_FAILURE = unchecked((int)0x800B010E);
        // CERT_TRUST_* chain errors that make a timestamp authority's chain unusable:
        // revoked, bad signature, wrong usage, untrusted root, cyclic, partial,
        // explicitly distrusted. Expiry is judged by WinTrust at the timestamp time.
        const uint TimestampChainFatal = 0x4 | 0x8 | 0x10 | 0x20 | 0x80 | 0x10000 | 0x4000000;

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct WINTRUST_FILE_INFO {
            public uint cbStruct;
            public string pcwszFilePath;
            public IntPtr hFile;
            public IntPtr pgKnownSubject;
        }

        [StructLayout(LayoutKind.Sequential)]
        struct WINTRUST_DATA {
            public uint cbStruct;
            public IntPtr pPolicyCallbackData;
            public IntPtr pSIPClientData;
            public uint dwUIChoice;
            public uint fdwRevocationChecks;
            public uint dwUnionChoice;
            public IntPtr pFile;
            public uint dwStateAction;
            public IntPtr hWVTStateData;
            public IntPtr pwszURLReference;
            public uint dwProvFlags;
            public uint dwUIContext;
            public IntPtr pSignatureSettings;
        }

        [StructLayout(LayoutKind.Sequential)]
        struct CRYPT_PROVIDER_SGNR {
            public uint cbStruct;
            public uint ftLow;
            public uint ftHigh;
            public uint csCertChain;
            public IntPtr pasCertChain;
            public uint dwSignerType;
            public IntPtr psSigner;
            public uint dwError;
            public uint csCounterSigners;
            public IntPtr pasCounterSigners;
            public IntPtr pChainContext;
        }

        [DllImport("wintrust.dll", ExactSpelling = true, SetLastError = true)]
        static extern int WinVerifyTrust(IntPtr hwnd, ref Guid action, ref WINTRUST_DATA data);
        [DllImport("wintrust.dll", ExactSpelling = true)]
        static extern IntPtr WTHelperProvDataFromStateData(IntPtr state);
        [DllImport("wintrust.dll", ExactSpelling = true)]
        static extern IntPtr WTHelperGetProvSignerFromChain(IntPtr provider, uint signer,
            [MarshalAs(UnmanagedType.Bool)] bool counterSigner, uint counterSignerIndex);
        [DllImport("wintrust.dll", ExactSpelling = true)]
        static extern IntPtr WTHelperGetProvCertFromChain(IntPtr signer, uint index);

        // Verifies the file through its open handle: WinTrust reads the same
        // bytes the caller hashed and will execute. Revocation is checked for
        // the whole chain online; an unknown revocation status is a failure.
        // Lifetime signing is not requested, so a trusted timestamp keeps a
        // signature valid after its certificate expires.
        public static SignatureResult Verify(string path, SafeFileHandle handle) {
            if (handle == null || handle.IsInvalid || handle.IsClosed) throw new ArgumentException("An open installer handle is required.");
            var result = new SignatureResult();
            var file = new WINTRUST_FILE_INFO();
            file.cbStruct = (uint)Marshal.SizeOf(typeof(WINTRUST_FILE_INFO));
            file.pcwszFilePath = path;
            bool added = false;
            handle.DangerousAddRef(ref added);
            IntPtr filePointer = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(WINTRUST_FILE_INFO)));
            var data = new WINTRUST_DATA();
            data.cbStruct = (uint)Marshal.SizeOf(typeof(WINTRUST_DATA));
            data.dwUIChoice = WTD_UI_NONE;
            data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
            data.dwUnionChoice = WTD_CHOICE_FILE;
            data.dwStateAction = WTD_STATEACTION_VERIFY;
            data.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN | WTD_DISABLE_MD2_MD4;
            Guid action = GenericVerifyV2;
            bool marshalled = false;
            try {
                file.hFile = handle.DangerousGetHandle();
                Marshal.StructureToPtr(file, filePointer, false);
                marshalled = true;
                data.pFile = filePointer;
                int code = WinVerifyTrust(new IntPtr(-1), ref action, ref data);
                int lastError = Marshal.GetLastWin32Error();
                result.Code = code;
                if (code == TRUST_E_NOSIGNATURE || code == TRUST_E_SUBJECT_FORM_UNKNOWN || code == TRUST_E_PROVIDER_UNKNOWN) {
                    // TRUST_E_NOSIGNATURE also covers a present but unreadable
                    // signature; only these last errors mean "not signed".
                    bool unsigned = code != TRUST_E_NOSIGNATURE || lastError == TRUST_E_NOSIGNATURE ||
                        lastError == TRUST_E_SUBJECT_FORM_UNKNOWN || lastError == TRUST_E_PROVIDER_UNKNOWN;
                    result.Status = unsigned ? "Unsigned" : "Invalid";
                    if (!unsigned) result.Code = lastError;
                    return result;
                }
                if (code == CRYPT_E_REVOCATION_OFFLINE || code == CERT_E_REVOCATION_FAILURE || code == CRYPT_E_NO_REVOCATION_CHECK) {
                    result.Status = "RevocationUnknown";
                    return result;
                }
                if (code != 0) { result.Status = "Invalid"; return result; }
                IntPtr provider = WTHelperProvDataFromStateData(data.hWVTStateData);
                IntPtr signerPointer = provider == IntPtr.Zero ? IntPtr.Zero : WTHelperGetProvSignerFromChain(provider, 0, false, 0);
                if (signerPointer == IntPtr.Zero) { result.Status = "Invalid"; return result; }
                var signer = (CRYPT_PROVIDER_SGNR)Marshal.PtrToStructure(signerPointer, typeof(CRYPT_PROVIDER_SGNR));
                if (signer.csCertChain == 0) { result.Status = "Invalid"; return result; }
                var thumbprints = new string[signer.csCertChain];
                var hashes = new string[signer.csCertChain];
                for (uint i = 0; i < signer.csCertChain; i++) {
                    IntPtr providerCert = WTHelperGetProvCertFromChain(signerPointer, i);
                    IntPtr context = providerCert == IntPtr.Zero ? IntPtr.Zero : Marshal.ReadIntPtr(providerCert, IntPtr.Size);
                    if (context == IntPtr.Zero) { result.Status = "Invalid"; return result; }
                    using (var certificate = new X509Certificate2(context)) {
                        thumbprints[i] = certificate.Thumbprint.ToUpperInvariant();
                        using (var sha256 = System.Security.Cryptography.SHA256.Create())
                            hashes[i] = BitConverter.ToString(sha256.ComputeHash(certificate.RawData)).Replace("-", "");
                        if (i == 0) result.Subject = certificate.Subject;
                    }
                }
                result.ChainThumbprints = thumbprints;
                result.ChainSha256 = hashes;
                // A counter-signature (Authenticode or RFC 3161 timestamp) counts
                // only if WinTrust verified it and its chain is usable. WinTrust
                // otherwise falls back to the current time while the signing
                // certificate is still valid, so mere presence proves nothing.
                result.TimestampError = -1;
                if (signer.csCounterSigners > 0) {
                    IntPtr counterPointer = WTHelperGetProvSignerFromChain(provider, 0, true, 0);
                    if (counterPointer != IntPtr.Zero) {
                        var counter = (CRYPT_PROVIDER_SGNR)Marshal.PtrToStructure(counterPointer, typeof(CRYPT_PROVIDER_SGNR));
                        result.TimestampError = unchecked((int)counter.dwError);
                        uint chainErrors = counter.pChainContext == IntPtr.Zero ? uint.MaxValue :
                            unchecked((uint)Marshal.ReadInt32(counter.pChainContext, 4));
                        result.Timestamped = counter.dwError == 0 && counter.csCertChain > 0 && (chainErrors & TimestampChainFatal) == 0;
                    }
                }
                result.Status = "Trusted";
                return result;
            } finally {
                if (data.hWVTStateData != IntPtr.Zero) {
                    data.dwStateAction = WTD_STATEACTION_CLOSE;
                    WinVerifyTrust(new IntPtr(-1), ref action, ref data);
                }
                if (marshalled) Marshal.DestroyStructure(filePointer, typeof(WINTRUST_FILE_INFO));
                Marshal.FreeHGlobal(filePointer);
                if (added) handle.DangerousRelease();
            }
        }
    }
}
'@
}

function Receive-GesherUpdate([object] $Release, [string] $DestinationDirectory,
    [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    $releaseInfo = Assert-GesherUpdateRelease $Release
    $CancellationToken.ThrowIfCancellationRequested()
    $directory = Join-Path ([IO.Path]::GetFullPath($DestinationDirectory)) ('gesher-update-' + [guid]::NewGuid().ToString('N'))
    $partial = Join-Path $directory ($releaseInfo.AssetName + '.partial')
    $path = Join-Path $directory $releaseInfo.AssetName
    $completed = $false
    try {
        $null = [IO.Directory]::CreateDirectory($directory)
        Assert-GesherUpdateChecksums -Release $releaseInfo -Directory $directory -CancellationToken $CancellationToken
        $CancellationToken.ThrowIfCancellationRequested()
        Invoke-GesherUpdateDownload -Uri $releaseInfo.DownloadUrl -Path $partial -ExpectedSize $releaseInfo.Size -CancellationToken $CancellationToken
        $CancellationToken.ThrowIfCancellationRequested()
        $installerStream = [IO.File]::Open($partial, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        $rejection = $null
        try { Assert-GesherUpdateInstaller -Path $partial -Release $releaseInfo -Stream $installerStream -CancellationToken $CancellationToken }
        catch { $rejection = $_.Exception }
        finally { $installerStream.Dispose() }
        if ($rejection) {
            if ((Get-GesherUpdateProvenanceReason $rejection) -ceq 'Revocation') {
                # Length, digest, checksum list and version already matched; only
                # the revocation status was unavailable. Keep the staged file so a
                # retry need not download it again. It is still rejected: starting
                # it re-runs every check, revocation included.
                [IO.File]::Move($partial, $path)
                $completed = $true
                $rejection.Data['GesherUpdateDownload'] = [pscustomobject]@{ Path = $path; Directory = $directory; Release = $releaseInfo }
            }
            throw $rejection
        }
        $CancellationToken.ThrowIfCancellationRequested()
        [IO.File]::Move($partial, $path)
        $completed = $true
        return [pscustomobject]@{ Path = $path; Directory = $directory; Release = $releaseInfo }
    } finally {
        if (-not $completed -and [IO.Directory]::Exists($directory)) { [IO.Directory]::Delete($directory, $true) }
    }
}

function Start-GesherUpdateProcess([string] $Path, [string] $Arguments, [string] $WorkingDirectory) {
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = $Path
    $info.Arguments = $Arguments
    $info.WorkingDirectory = $WorkingDirectory
    $info.UseShellExecute = $false
    return [Diagnostics.Process]::Start($info)
}

function Start-GesherUpdateInstaller([object] $Download, [string] $InstallDirectory,
    [Threading.CancellationToken] $CancellationToken = [Threading.CancellationToken]::None) {
    $CancellationToken.ThrowIfCancellationRequested()
    $releaseInfo = Assert-GesherUpdateRelease $Download.Release
    $installPath = [IO.Path]::GetFullPath($InstallDirectory)
    $current = Get-GesherInstalledVersion -InstallDirectory $installPath
    if (-not $current -or [version] $releaseInfo.Version -le [version] $current) { throw 'The installer is not newer than this Gesher installation.' }
    $path = [IO.Path]::GetFullPath($Download.Path)
    $directory = [IO.Path]::GetFullPath($Download.Directory)
    $expectedPath = [IO.Path]::GetFullPath((Join-Path $directory $releaseInfo.AssetName))
    if (-not [string]::Equals($path, $expectedPath, [StringComparison]::OrdinalIgnoreCase)) { throw 'Unexpected downloaded installer path.' }
    if ($installPath.IndexOfAny([char[]] @([char] 0, [char] 10, [char] 13, [char] 34)) -ge 0) { throw 'Invalid installation directory.' }
    # Escape trailing backslashes before the closing quote using Windows argv rules.
    $quotedDirectory = '"' + [regex]::Replace($installPath, '(\\+)$', '$1$1') + '"'
    . (Join-Path $PSScriptRoot 'gesher-runtime-files.ps1')
    # Keep both supported portable layouts in place: a flat Setup directory or
    # the ZIP's App runtime. Setup resolves the marker root before writing Data.
    $mode = if (Get-GesherPortableRoot $installPath) { ' /PORTABLE' } else { '' }
    $installerStream = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    try {
        # Keep the read handle open until CreateProcess returns: Windows cannot
        # replace or modify the verified bytes between validation and launch.
        Assert-GesherUpdateInstaller -Path $path -Release $releaseInfo -Stream $installerStream -CancellationToken $CancellationToken
        $CancellationToken.ThrowIfCancellationRequested()
        return Start-GesherUpdateProcess -Path $path -Arguments ('/NORESTART' + $mode + ' /DIR=' + $quotedDirectory) -WorkingDirectory $directory
    } finally { $installerStream.Dispose() }
}

function Get-GesherUpdatePreferences([string] $StateDirectory) {
    $defaults = [pscustomobject]@{ AutomaticChecks = $true; LastCheckUtc = $null }
    try {
        $path = Join-Path $StateDirectory 'update-settings.json'
        $file = Get-Item -LiteralPath $path -Force -ErrorAction Stop
        if ($file.PSIsContainer -or $file.Length -gt 16384) { return $defaults }
        $saved = [IO.File]::ReadAllText($file.FullName) | ConvertFrom-Json -ErrorAction Stop
        if ($saved -is [array] -or $saved.AutomaticChecks -isnot [bool]) { return $defaults }
        $last = if ($saved.LastCheckUtc -is [string]) { $saved.LastCheckUtc }
            elseif ($saved.LastCheckUtc -is [DateTime]) { $saved.LastCheckUtc.ToUniversalTime().ToString('o') }
            elseif ($saved.LastCheckUtc -is [DateTimeOffset]) { $saved.LastCheckUtc.UtcDateTime.ToString('o') }
            else { $null }
        return [pscustomobject]@{ AutomaticChecks = $saved.AutomaticChecks; LastCheckUtc = $last }
    } catch { return $defaults }
}

function Save-GesherUpdatePreferences([string] $StateDirectory, [object] $Preferences) {
    if ($Preferences.AutomaticChecks -isnot [bool] -or
        ($null -ne $Preferences.LastCheckUtc -and $Preferences.LastCheckUtc -isnot [string])) { throw 'Invalid update preferences.' }
    $directory = [IO.Path]::GetFullPath($StateDirectory)
    $null = [IO.Directory]::CreateDirectory($directory)
    $path = Join-Path $directory 'update-settings.json'
    $temporary = Join-Path $directory ('update-settings-' + [guid]::NewGuid().ToString('N') + '.tmp')
    $json = [pscustomobject]@{ AutomaticChecks = $Preferences.AutomaticChecks; LastCheckUtc = $Preferences.LastCheckUtc } | ConvertTo-Json -Compress
    try {
        [IO.File]::WriteAllText($temporary, $json, (New-Object Text.UTF8Encoding $false))
        if ([IO.File]::Exists($path)) { [IO.File]::Replace($temporary, $path, [NullString]::Value) }
        else { [IO.File]::Move($temporary, $path) }
    } finally { if ([IO.File]::Exists($temporary)) { [IO.File]::Delete($temporary) } }
}

function Test-GesherUpdateCheckDue([object] $Preferences, [DateTimeOffset] $Now = [DateTimeOffset]::UtcNow) {
    if ($Preferences.AutomaticChecks -isnot [bool] -or -not $Preferences.AutomaticChecks) { return $false }
    $last = [DateTimeOffset]::MinValue
    if ($Preferences.LastCheckUtc -isnot [string] -or -not [DateTimeOffset]::TryParse($Preferences.LastCheckUtc,
        [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref] $last)) { return $true }
    if ($last -gt $Now) { return $true }
    return ($Now - $last) -ge [TimeSpan]::FromHours(24)
}
