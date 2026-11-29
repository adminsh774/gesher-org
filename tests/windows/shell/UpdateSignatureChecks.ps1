param([string] $UpdaterPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-update.ps1'))

$ErrorActionPreference = 'Stop'
# Exercise the production Authenticode check (WinVerifyTrust through the open
# installer handle) and the handle lock on real Windows files. Only the publisher
# policy is replaced, so that a real signer can play the pinned publisher.
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Update signature checks require Windows.' }
. $UpdaterPath
$productionPolicy = ${function:Get-GesherUpdatePublisherPolicy}
$script:Policy = $null
function Get-GesherUpdatePublisherPolicy { if ($script:Policy) { $script:Policy } else { & $productionPolicy } }
$script:Checks = 0
function Assert-Signature([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
    $script:Checks++
}
function Open-Verified([string] $Path) { [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) }
function Get-Verdict([string] $Path) {
    $stream = Open-Verified $Path
    try { return Get-GesherUpdateSignature -Path $Path -Stream $stream } finally { $stream.Dispose() }
}
function Get-Rejection([string] $Path) {
    $stream = Open-Verified $Path
    try { Assert-GesherUpdatePublisher -Path $Path -Stream $stream; return $null }
    catch { return (Get-GesherUpdateProvenanceReason $_) }
    finally { $stream.Dispose() }
}
# The checks of a real trusted signature need online revocation (CRL/OCSP).
# In CI that precondition must hold; on a filtered or offline machine those
# checks are skipped with an explicit reason, never silently.
$requireOnline = $env:GITHUB_ACTIONS -eq 'true' -or $env:CI -eq 'true'
$script:Skipped = @()
function Skip-Signature([string] $Reason) {
    if ($requireOnline) { throw "Precondition failed in CI: $Reason" }
    Write-Host "SKIP: $Reason"
    $script:Skipped += $Reason
}
function New-PinnedPolicy([string] $Subject, [string[]] $Pins) {
    [pscustomobject]@{ SignatureRequired = $true; RequireTimestamp = $true; Publishers = @(@{ Subject = $Subject; CertificateSha256 = $Pins }) }
}
function Get-Sha256Hex([byte[]] $Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { [BitConverter]::ToString($sha.ComputeHash($Bytes)).Replace('-', '') } finally { $sha.Dispose() }
}
# Offset and length of the PE certificate table (the embedded PKCS #7 blob).
function Get-CertificateTable([byte[]] $Bytes) {
    $pe = [BitConverter]::ToInt32($Bytes, 0x3C)
    $optional = $pe + 24
    $directories = if ([BitConverter]::ToUInt16($Bytes, $optional) -eq 0x20B) { $optional + 112 } else { $optional + 96 }
    $offset = [BitConverter]::ToInt32($Bytes, $directories + 4 * 8)
    $size = [BitConverter]::ToInt32($Bytes, $directories + 4 * 8 + 4)
    return @($offset, $size)
}
function Find-Bytes([byte[]] $Haystack, [byte[]] $Needle, [int] $From, [int] $To) {
    for ($i = $From; $i -le $To - $Needle.Length; $i++) {
        $match = $true
        for ($j = 0; $j -lt $Needle.Length; $j++) { if ($Haystack[$i + $j] -ne $Needle[$j]) { $match = $false; break } }
        if ($match) { return $i }
    }
    return -1
}
# DER length at $Index (the byte after a tag): returns @(contentStart, contentLength).
function Read-DerLength([byte[]] $Bytes, [int] $Index) {
    $first = $Bytes[$Index]
    if ($first -lt 0x80) { return @(($Index + 1), [int]$first) }
    $count = $first -band 0x7F; $length = 0
    for ($k = 1; $k -le $count; $k++) { $length = ($length -shl 8) -bor $Bytes[$Index + $k] }
    return @(($Index + 1 + $count), $length)
}
function Find-SignTool {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    if (-not (Test-Path -LiteralPath $kits)) { return $null }
    Get-ChildItem -LiteralPath $kits -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending |
        ForEach-Object { Join-Path $_.FullName 'x64\signtool.exe' } | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
}

$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$work = Join-Path $tempRoot ('gesher update signatures ' + [char]0x05E9 + ' ' + [guid]::NewGuid())
$null = New-Item -ItemType Directory -Path $work
$certificate = $null
$nestedCertificate = $null
try {
    # An unsigned PE and a non-PE file are unsigned, and admitted only while the
    # installed policy requires no signature.
    $unsigned = Join-Path $work 'unsigned-fixture.dll'
    Add-Type -OutputAssembly $unsigned -TypeDefinition 'public static class GesherUnsignedUpdateFixture {}'
    $verdict = Get-Verdict $unsigned
    Assert-Signature ($verdict.Status -ceq 'Unsigned' -and $verdict.Code -eq [int]0x800B0100) ('Unsigned PE verdict: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
    Assert-Signature ($null -eq (Get-Rejection $unsigned)) 'The shipped policy refused an unsigned installer before releases are signed'
    $text = Join-Path $work 'not-a-program.bin'
    [IO.File]::WriteAllText($text, 'not a program')
    Assert-Signature ((Get-Verdict $text).Status -ceq 'Unsigned') 'A non-PE file was not reported as unsigned'
    $pinned = New-PinnedPolicy 'CN=Gesher Fixture Publisher, O=Gesher Fixture Publisher, C=IL' @('E' * 64)
    $script:Policy = $pinned
    Assert-Signature ((Get-Rejection $unsigned) -ceq 'Unsigned') 'An unsigned installer was admitted where a signature is required'
    $script:Policy = $null

    # A real embedded Authenticode signature from the host: the first trusted
    # program with an embedded signature and a verified RFC 3161 or Authenticode
    # timestamp that this test can locate. Files that Windows also knows from a
    # system catalog are skipped: like a downloaded installer, the file must
    # stand on its embedded signature alone.
    $rfc3161 = [byte[]] @(0x06, 0x0A, 0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x03, 0x03, 0x01)
    $counterSignature = [byte[]] @(0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x09, 0x06)
    $signed = $null; $revocationOffline = @()
    $git = Get-Command git.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    foreach ($candidate in @("$env:ProgramFiles\dotnet\dotnet.exe", "$env:ProgramFiles\PowerShell\7\pwsh.exe", "$env:ProgramFiles\Git\cmd\git.exe") +
        @($git | ForEach-Object Source) +
        @(Get-ChildItem -LiteralPath "$env:ProgramFiles" -Filter '*.exe' -File -Recurse -Depth 3 -ErrorAction SilentlyContinue | Select-Object -First 300 | ForEach-Object FullName)) {
        if (-not $candidate -or -not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
        if ((Get-AuthenticodeSignature -LiteralPath $candidate).SignatureType -ne 'Authenticode') { continue }
        $verdict = Get-Verdict $candidate
        if ($verdict.Status -ceq 'RevocationUnknown') {
            # Fail closed with the distinct reason.
            Assert-Signature ((Get-Rejection $candidate) -ceq 'Revocation') 'An unknown revocation status admitted a signed file or used another reason'
            $revocationOffline += $candidate
            continue
        }
        if ($verdict.Status -cne 'Trusted' -or -not $verdict.Timestamped) { continue }
        $bytes = [IO.File]::ReadAllBytes($candidate)
        $table = Get-CertificateTable $bytes
        if ($table[0] -le 0 -or $table[1] -le 8) { continue }
        if ((Find-Bytes $bytes $rfc3161 $table[0] ($table[0] + $table[1])) -lt 0 -and
            (Find-Bytes $bytes $counterSignature $table[0] ($table[0] + $table[1])) -lt 0) { continue }
        $signed = $candidate; break
    }
    if (-not $signed) {
        Skip-Signature ("no trusted, timestamped embedded signature could be verified online (revocation unavailable for {0} candidates)" -f $revocationOffline.Count)
    } else {
        $verdict = Get-Verdict $signed
        $chain = @($verdict.ChainThumbprints)
        $hashes = @($verdict.ChainSha256)
        Assert-Signature ($verdict.Subject -and $chain.Count -ge 2 -and $hashes.Count -eq $chain.Count -and
            ($hashes | Where-Object { $_ -cnotmatch '\A[0-9A-F]{64}\z' }).Count -eq 0) 'The trusted signer identity or chain was not reported'
        $reference = Get-AuthenticodeSignature -LiteralPath $signed
        Assert-Signature ($reference.SignerCertificate.Thumbprint -ceq $chain[0]) 'WinVerifyTrust reported a different signer from Windows'
        Assert-Signature ((Get-Sha256Hex $reference.SignerCertificate.RawData) -ceq $hashes[0]) 'The reported leaf SHA-256 is wrong'
        Assert-Signature ($verdict.TimestampError -eq 0) 'A verified timestamp reported an error'
        "INFO: real signer $signed : $($verdict.Subject), root $($hashes[-1])"
        Assert-Signature ($null -eq (Get-Rejection $signed)) 'A trusted signature was refused while no publisher is pinned'
        $script:Policy = New-PinnedPolicy $verdict.Subject @($hashes[-1])
        Assert-Signature ($null -eq (Get-Rejection $signed)) 'The pinned publisher and root were refused'
        $script:Policy = New-PinnedPolicy $verdict.Subject @(('F' * 64), $hashes[1])
        Assert-Signature ($null -eq (Get-Rejection $signed)) 'The pinned issuing CA was refused'
        $script:Policy = New-PinnedPolicy $verdict.Subject @('F' * 64)
        Assert-Signature ((Get-Rejection $signed) -ceq 'Publisher') 'A signature chaining to another CA was admitted'
        $script:Policy = New-PinnedPolicy $verdict.Subject @($hashes[0])
        Assert-Signature ((Get-Rejection $signed) -ceq 'Publisher') 'A leaf hash was accepted as a CA pin'
        $script:Policy = $pinned
        Assert-Signature ((Get-Rejection $signed) -ceq 'Publisher') 'A trusted signature from another publisher was admitted'
        $script:Policy = $null

        # The downloader verifies the staged ".partial" name; the SIP is chosen by content.
        $partial = Join-Path $work 'gesher-setup-0.2.0.exe.partial'
        Copy-Item -LiteralPath $signed -Destination $partial
        Assert-Signature ((Get-Verdict $partial).Status -ceq 'Trusted') 'A signed installer staged as .partial was not verified'

        # Bytes changed after signing: WinVerifyTrust rejects the digest.
        $tampered = Join-Path $work 'tampered.exe'
        $bytes = [IO.File]::ReadAllBytes($signed)
        $bytes[[int]($bytes.Length / 3)] = $bytes[[int]($bytes.Length / 3)] -bxor 0xFF
        [IO.File]::WriteAllBytes($tampered, $bytes)
        $verdict = Get-Verdict $tampered
        Assert-Signature ($verdict.Status -ceq 'Invalid') ('A modified signed file was not invalid: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
        Assert-Signature ((Get-Rejection $tampered) -ceq 'Signature') 'A modified signed file was admitted'

        # A damaged timestamp: one digit of the time the timestamp authority
        # signed is changed, so its signature no longer matches. The
        # counter-signature is unauthenticated data, so the file digest still
        # matches; the timestamp must not count as verified.
        $original = Get-Verdict $signed
        $bytes = [IO.File]::ReadAllBytes($signed)
        $table = Get-CertificateTable $bytes
        $oid = Find-Bytes $bytes $rfc3161 $table[0] ($table[0] + $table[1])
        if ($oid -lt 0) { $oid = Find-Bytes $bytes $counterSignature $table[0] ($table[0] + $table[1]); $oidLength = $counterSignature.Length } else { $oidLength = $rfc3161.Length }
        $set = $oid + $oidLength
        Assert-Signature ($bytes[$set] -eq 0x31) 'The timestamp attribute value was not found'
        $content = Read-DerLength $bytes ($set + 1)
        # The signed time inside the timestamp: a GeneralizedTime (RFC 3161
        # TSTInfo) or UTCTime (signingTime of an Authenticode counter-signature).
        $flip = -1
        for ($i = $content[0]; $i -lt $content[0] + $content[1] - 2 -and $flip -lt 0; $i++) {
            if (($bytes[$i] -eq 0x18 -or $bytes[$i] -eq 0x17) -and $bytes[$i + 1] -ge 13 -and $bytes[$i + 1] -le 24) {
                $end = $i + 2 + $bytes[$i + 1] - 1
                if ($end -lt $bytes.Length -and $bytes[$end] -eq 0x5A -and $bytes[$i + 2] -ge 0x30 -and $bytes[$i + 2] -le 0x39) { $flip = $i + 2 + 11 }
            }
        }
        Assert-Signature ($flip -gt 0) 'The signed time of the timestamp was not found'
        # Change the minute's last digit to another digit, keeping valid syntax.
        $bytes[$flip] = if ($bytes[$flip] -eq 0x30) { 0x31 } else { $bytes[$flip] - 1 }
        $badTimestamp = Join-Path $work 'bad-timestamp.exe'
        [IO.File]::WriteAllBytes($badTimestamp, $bytes)
        $verdict = Get-Verdict $badTimestamp
        Assert-Signature (-not ($verdict.Status -ceq 'Trusted' -and $verdict.Timestamped)) ('A damaged timestamp was accepted as verified: {0} 0x{1:X8} timestamp error 0x{2:X8}' -f $verdict.Status, $verdict.Code, $verdict.TimestampError)
        $script:Policy = New-PinnedPolicy $original.Subject @($original.ChainSha256[-1])
        Assert-Signature ((Get-Rejection $badTimestamp) -ceq 'Signature') 'The pinned publisher was accepted with a damaged timestamp'
        $script:Policy = $null
        "INFO: damaged timestamp verdict: $($verdict.Status) 0x{0:X8}, timestamp error 0x{1:X8}" -f $verdict.Code, $verdict.TimestampError

        # A nested (secondary) signature appended by another signer is never
        # evaluated: only the primary signer can satisfy a pin.
        $signTool = Find-SignTool
        if (-not $signTool) { Skip-Signature 'signtool.exe (Windows SDK) is not installed; the nested-signature case needs it' }
        else {
            $nestedCertificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=Gesher Nested Signature Fixture' -CertStoreLocation 'Cert:\CurrentUser\My' -NotAfter (Get-Date).AddDays(1)
            $dual = Join-Path $work 'dual-signed.exe'
            Copy-Item -LiteralPath $signed -Destination $dual
            $output = & $signTool sign /as /fd sha256 /s My /sha1 $nestedCertificate.Thumbprint $dual 2>&1 | Out-String
            Assert-Signature ($LASTEXITCODE -eq 0) "signtool could not append a nested signature: $output"
            $verdict = Get-Verdict $dual
            Assert-Signature ($verdict.Status -ceq 'Trusted' -and $verdict.Subject -ceq $original.Subject -and $verdict.ChainThumbprints[0] -ceq $original.ChainThumbprints[0]) 'The primary signer was not the one evaluated'
            $nestedHash = Get-Sha256Hex $nestedCertificate.RawData
            $script:Policy = New-PinnedPolicy 'CN=Gesher Nested Signature Fixture' @($nestedHash)
            Assert-Signature ((Get-Rejection $dual) -ceq 'Publisher') 'An appended secondary signature satisfied the publisher pin'
            $script:Policy = New-PinnedPolicy $original.Subject @($original.ChainSha256[-1])
            Assert-Signature ($null -eq (Get-Rejection $dual)) 'A nested signature broke verification of the pinned primary signer'
            $script:Policy = $null
        }
    }

    # A signature from a certificate that does not chain to a trusted root.
    $certificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=Gesher Untrusted Update Fixture' -CertStoreLocation 'Cert:\CurrentUser\My' -NotAfter (Get-Date).AddDays(1)
    $selfSigned = Join-Path $work 'self-signed.dll'
    Copy-Item -LiteralPath $unsigned -Destination $selfSigned
    $null = Set-AuthenticodeSignature -LiteralPath $selfSigned -Certificate $certificate -HashAlgorithm SHA256
    $verdict = Get-Verdict $selfSigned
    Assert-Signature ($verdict.Status -ceq 'Invalid' -and $verdict.Code -eq [int]0x800B0109) ('An untrusted self-signed file was not rejected as CERT_E_UNTRUSTEDROOT: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
    Assert-Signature ((Get-Rejection $selfSigned) -ceq 'Signature') 'An untrusted signature was admitted under the shipped policy'

    # The verified handle keeps the file from being modified, replaced, renamed
    # or deleted until it is closed (after CreateProcess has opened the image).
    $locked = Join-Path $work 'locked'
    $null = New-Item -ItemType Directory -Path $locked
    $installer = Join-Path $locked 'gesher-setup-0.2.0.exe'
    Copy-Item -LiteralPath $unsigned -Destination $installer
    $stream = Open-Verified $installer
    try {
        $null = Get-GesherUpdateSignature -Path $installer -Stream $stream
        foreach ($attempt in @(
            @{ Name = 'write'; Action = { ([IO.File]::Open($installer, 'Open', 'ReadWrite', 'ReadWrite')).Dispose() } },
            @{ Name = 'delete'; Action = { [IO.File]::Delete($installer) } },
            @{ Name = 'rename'; Action = { [IO.File]::Move($installer, (Join-Path $locked 'other.exe')) } },
            @{ Name = 'replace'; Action = { [IO.File]::Copy($text, $installer, $true) } },
            @{ Name = 'directory rename'; Action = { [IO.Directory]::Move($locked, (Join-Path $work 'moved')) } })) {
            $blocked = $false
            try { & $attempt.Action } catch { $blocked = $true }
            Assert-Signature $blocked "The verified installer could be changed while locked: $($attempt.Name)"
        }
    } finally { $stream.Dispose() }
    Assert-Signature ((Get-FileHash -LiteralPath $installer).Hash -ceq (Get-FileHash -LiteralPath $unsigned).Hash) 'The locked installer bytes changed'
    $skippedText = if ($script:Skipped.Count) { '; SKIPPED: ' + ($script:Skipped -join '; ') } else { '' }
    "PASS: update publisher verification contracts ($script:Checks checks$skippedText)"
} finally {
    foreach ($created in $certificate, $nestedCertificate) {
        if ($created) { Remove-Item -LiteralPath ("Cert:\CurrentUser\My\" + $created.Thumbprint) -Force -ErrorAction SilentlyContinue }
    }
    $parent = [IO.Path]::GetFullPath((Split-Path $work)).TrimEnd([IO.Path]::DirectorySeparatorChar)
    if ($parent -ne $tempRoot.TrimEnd([IO.Path]::DirectorySeparatorChar)) { throw 'Unexpected signature test cleanup path' }
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
