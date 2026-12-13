# Mac direct download (Developer ID DMG)

The website build: a Developer ID signed, Apple-notarized DMG, built by
`tool/build_macos_direct.sh`. The App Store build stays separate
(`APP_STORE_RELEASE.md`). Both use bundle id `com.thinkswift.softphoneapp` and
the same Apple team. The DMG build is **not sandboxed** (so its in-app updater can
replace the app in Applications); the App Store build is. Because of that the two
builds keep their data in different places: someone who switches from one to the
other signs in again.

## One-time setup on the build Mac

1. **Certificate:** "Developer ID Application" certificate with its private key
   in the login keychain. Check: `security find-identity -v -p codesigning`.
2. **Provisioning profile:** developer.apple.com, Certificates, IDs & Profiles,
   Profiles, add, choose **Developer ID** under Distribution, then Mac. Pick the
   App ID `com.thinkswift.softphoneapp` (its Keychain Sharing capability must be
   on) and the Developer ID Application certificate. Download the
   `.provisionprofile`. The profile is needed because the app uses a keychain
   access group; without it the signed app will not launch.
3. **Notarization login** (typed on the Mac, not pasted anywhere else):

   ```bash
   xcrun notarytool store-credentials "voipcloud-notary" \
     --apple-id "<Apple ID email>" --team-id "<TEAM ID>"
   ```

   It asks for an app-specific password (appleid.apple.com, Sign-In and
   Security, App-Specific Passwords). The login stays in the keychain.

## Build

```bash
TEAM_ID=<TEAM ID> \
SIGN_IDENTITY="Developer ID Application: <name> (<TEAM ID>)" \
PROFILE="$HOME/Downloads/<profile>.provisionprofile" \
bash tool/build_macos_direct.sh
```

The script builds, signs every nested library and plug-in with the hardened
runtime, signs the app (unsandboxed) with `macos/Runner/ReleaseDirect.entitlements`, creates and
signs the DMG, submits it to Apple, staples the approval and verifies it. It
prints the SHA-256 and size of the final DMG; record both with the release.

## Acceptance (before publishing)

- Download the DMG through a browser on a **different** Mac with Gatekeeper on:
  it opens with no warning beyond "downloaded from the internet".
- Drag to Applications, open, sign in, place and receive a call with audio both
  ways (the incoming-connections entitlement matters here).
- Microphone permission prompt appears; quitting and relaunching keeps the
  sign-in.

## Updates

The script builds with `--dart-define=DIRECT_DISTRIBUTION=true`, which turns on
the in-app updater (Settings, About; and the nightly 23:00 download with the
23:20 restart). App Store builds never set it and never update themselves.

The updater downloads the DMG named in the update list's `macos-arm64` entry,
checks its SHA-256, copies the app out of it, and requires the same bundle
identifier and Apple team as the running app plus Gatekeeper acceptance. A
helper script then waits for the app to quit, swaps the apps, reopens, and puts
the old app back if the new one does not stay running for 20 seconds (log:
`~/Library/Application Support/<bundle id>/Updates/Previous/update.log`). It only
works when the folder holding the app is writable by the user (normal for
admin accounts using /Applications); otherwise users get a manual-download
message.

## Not done yet

- The update portal does not publish the DMG yet (the `macos-arm64` entry in
  the update list), and the website download page does not link it.
