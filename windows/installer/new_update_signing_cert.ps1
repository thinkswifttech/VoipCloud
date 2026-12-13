<#
Creates the self-signed code-signing certificate used to sign VoipCloud MSI
updates, and prints everything the other pieces need:

  * the SHA-1 thumbprint     -> VOIPCLOUD_WINDOWS_SIGNING_THUMBPRINT (build_msi.ps1)
  * the SHA-256 fingerprint  -> the update portal's approved-sha256 file and
                                windows/runner/update_signers.h (the app)
  * a public .cer and .pem   -> the portal's CA bundle (the .pem)

The private key stays in this user's certificate store and is NOT exportable
unless -ExportPfx is used, which asks for a password and writes a protected
backup. Never put the PFX, its password or the private key in the repository,
chat or a ticket. The public .cer/.pem files are safe to share.

A self-signed certificate proves "signed by whoever holds this key" to the
update portal and to the app, because both pin its fingerprint. Windows itself
does not trust it, so manual installs still show an unknown-publisher prompt.
Replace it with the Azure Artifact Signing route when that is available.
#>
[CmdletBinding()]
param(
  [string]$Subject = "CN=ThinkSwift VoipCloud Updates, O=ThinkSwift",
  [int]$YearsValid = 5,
  [string]$OutputDirectory = (Join-Path $PSScriptRoot "..\..\build\signing"),
  # Trust the certificate on this PC (needed so build_msi.ps1's signtool
  # verification passes here). Windows shows a confirmation dialog.
  [switch]$TrustOnThisPc,
  # Also write a password-protected PFX backup (the password is typed hidden).
  [switch]$ExportPfx
)

$ErrorActionPreference = "Stop"

$existing = @(Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert |
    Where-Object { $_.Subject -eq $Subject -and $_.NotAfter -gt (Get-Date) })
if ($existing.Count -gt 0) {
  $cert = $existing | Sort-Object NotAfter -Descending | Select-Object -First 1
  Write-Host "Using the existing certificate (expires $($cert.NotAfter.ToString('yyyy-MM-dd')))."
} else {
  $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject `
    -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 `
    -KeyExportPolicy $(if ($ExportPfx) { "Exportable" } else { "NonExportable" }) `
    -CertStoreLocation Cert:\CurrentUser\My `
    -NotAfter (Get-Date).AddYears($YearsValid)
  Write-Host "Created a new certificate (expires $($cert.NotAfter.ToString('yyyy-MM-dd')))."
}

$sha256 = [BitConverter]::ToString(
    [Security.Cryptography.SHA256]::Create().ComputeHash($cert.RawData)
  ).Replace("-", "").ToLowerInvariant()

$directory = New-Item -ItemType Directory -Force -Path $OutputDirectory
$cerPath = Join-Path $directory.FullName "voipcloud-update-signing.cer"
$pemPath = Join-Path $directory.FullName "voipcloud-update-signing.pem"
[IO.File]::WriteAllBytes($cerPath, $cert.RawData)
$base64 = [Convert]::ToBase64String($cert.RawData, "InsertLineBreaks")
[IO.File]::WriteAllText($pemPath,
  "-----BEGIN CERTIFICATE-----`n$base64`n-----END CERTIFICATE-----`n")

if ($TrustOnThisPc) {
  Import-Certificate -FilePath $cerPath -CertStoreLocation Cert:\CurrentUser\Root | Out-Null
  Write-Host "Trusted on this PC (current user)."
}

if ($ExportPfx) {
  $password = Read-Host "PFX password (not shown)" -AsSecureString
  $pfxPath = Join-Path $directory.FullName "voipcloud-update-signing.pfx"
  Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $password | Out-Null
  Write-Host "PFX backup written to $pfxPath. Store it in the vault and delete this copy."
}

Write-Host ""
Write-Host "Subject:            $($cert.Subject)"
Write-Host "Expires:            $($cert.NotAfter.ToString('yyyy-MM-dd'))"
Write-Host "SHA-1 thumbprint:   $($cert.Thumbprint)"
Write-Host "SHA-256 fingerprint: $sha256"
Write-Host "Public files:       $cerPath"
Write-Host "                    $pemPath"
Write-Host ""
Write-Host "Next steps"
Write-Host "1. Build signed MSIs (this PC):"
Write-Host "     `$env:VOIPCLOUD_WINDOWS_SIGNING_THUMBPRINT = '$($cert.Thumbprint)'"
if (-not $TrustOnThisPc) {
  Write-Host "   build_msi.ps1 verifies the signature, which fails until this PC trusts the"
  Write-Host "   certificate: rerun this script with -TrustOnThisPc."
}
Write-Host "2. Update portal (server, as root): add this line to"
Write-Host "   /etc/voipcloud-desktop-signing/approved-sha256 (at most 4 lines):"
Write-Host "     $sha256"
Write-Host "   and make its 'ca_file' a bundle that holds the system CAs plus the .pem:"
Write-Host "     cat /etc/ssl/certs/ca-certificates.crt voipcloud-update-signing.pem \"
Write-Host "       > /etc/voipcloud-desktop-signing/ca-bundle.pem"
Write-Host "   then point voipcloud_desktop_releases.windows.signing.ca_file at it."
Write-Host "3. App: put this in windows/runner/update_signers.h, rebuild, release:"
Write-Host "     L`"$sha256`","
Write-Host "   Do this in the build BEFORE the first signed update is published; older"
Write-Host "   apps without the pin keep accepting updates on their checksum alone."
