#pragma once

// SHA-256 fingerprints (lowercase hex, no spaces) of the certificates allowed
// to sign VoipCloud update installers, ending with nullptr.
//
// While the list is empty an update is accepted on its checksum alone (the
// current unsigned releases). As soon as one fingerprint is listed, every
// update must carry a signature whose signer certificate matches one of them,
// and a tampered or unsigned installer is refused before it runs.
//
// Pinning a certificate fits a self-signed or fixed publisher certificate. A
// publisher whose certificate rotates (Azure Artifact Signing) needs a policy
// on the issuer and profile instead of a fingerprint.
inline const wchar_t* const kApprovedSignerSha256[] = {
    // CN=ThinkSwift VoipCloud Updates, O=ThinkSwift (self-signed, expires 2031-11-26)
    L"7086ebd375a5f38eeceff59f1a35f28c13f505ae8d298bfa6d88dc43dee7c0a1",
    nullptr,
};
