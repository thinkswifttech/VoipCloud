import 'dart:io';

import 'package:crypto/crypto.dart';
import 'package:dio/dio.dart';
import 'package:flutter/services.dart';
import 'package:path_provider/path_provider.dart';

import 'desktop_update.dart';
import 'windows_update_installer.dart' show InsufficientStorageException;

/// Runs a command and returns its result. Replaced in tests.
typedef ProcessRunner =
    Future<ProcessResult> Function(String executable, List<String> arguments);

Future<ProcessResult> _runProcess(String executable, List<String> arguments) =>
    Process.run(executable, arguments);

/// What `codesign -dv` says about a signed app.
class AppSignature {
  const AppSignature({required this.identifier, required this.teamId});

  final String identifier;
  final String teamId;

  /// Reads `Identifier=` and `TeamIdentifier=` from `codesign -dv` output.
  /// A missing or "not set" team means the app is not Developer ID signed.
  static AppSignature? parse(String output) {
    String? value(String key) {
      for (final line in output.split('\n')) {
        if (line.startsWith('$key=')) {
          return line.substring(key.length + 1).trim();
        }
      }
      return null;
    }

    final identifier = value('Identifier');
    final team = value('TeamIdentifier');
    if (identifier == null ||
        team == null ||
        team.isEmpty ||
        team == 'not set') {
      return null;
    }
    return AppSignature(identifier: identifier, teamId: team);
  }
}

class MacUpdateException implements Exception {
  const MacUpdateException(this.message);

  final String message;

  @override
  String toString() => message;
}

/// Updates the website (DMG) Mac build. The new app is taken out of the DMG,
/// must be signed by the same Apple team as the running app and pass Apple's
/// own check, and replaces the old app only while the old one is not running.
/// The old app is kept until the new one has stayed up for 20 seconds, and put
/// back if it does not.
class MacOsUpdateInstaller {
  MacOsUpdateInstaller({
    Dio? dio,
    MethodChannel? channel,
    Directory? workDirectory,
    ProcessRunner? run,
    String? appBundlePath,
    int? processId,
    bool? isMacOs,
  }) : _dio = dio ?? Dio(),
       _channel = channel ?? const MethodChannel('voipcloud/mac_update'),
       _workDirectory = workDirectory,
       _run = run ?? _runProcess,
       _appBundlePath = appBundlePath,
       _processId = processId,
       _isMacOs = isMacOs ?? Platform.isMacOS;

  static const int maximumDmgBytes = 256 * 1024 * 1024;
  static const int minimumFreeBytes = 512 * 1024 * 1024;
  static const String bundleName = 'VoipCloud.app';

  final Dio _dio;
  final MethodChannel _channel;
  final Directory? _workDirectory;
  final ProcessRunner _run;
  final String? _appBundlePath;
  final int? _processId;
  final bool _isMacOs;

  /// The installed app: `.../VoipCloud.app`.
  String get appBundle {
    final configured = _appBundlePath;
    if (configured != null) return configured;
    // .../VoipCloud.app/Contents/MacOS/VoipCloud
    return File(Platform.resolvedExecutable).parent.parent.parent.path;
  }

  Future<Directory> _work() async {
    final root =
        _workDirectory ??
        Directory('${(await getApplicationSupportDirectory()).path}/Updates');
    await root.create(recursive: true);
    return root;
  }

  /// True when this install can be replaced without asking for a password:
  /// the folder holding the app is writable by the current user.
  Future<bool> canReplaceItself() async {
    if (!_isMacOs) return false;
    final parent = File(appBundle).parent;
    try {
      final probe = File('${parent.path}/.voipcloud-write-test-$pid');
      await probe.writeAsString('');
      await probe.delete();
      return true;
    } on FileSystemException {
      return false;
    }
  }

  /// Downloads the DMG and checks its size and SHA-256.
  Future<File> prepare(
    DesktopRelease release, {
    void Function(double progress)? onProgress,
  }) async {
    if (!_isMacOs) {
      throw UnsupportedError('Automatic installation is macOS-only.');
    }
    final fileName = 'VoipCloud-${release.version}+${release.build}-macos.dmg';
    if (release.downloadUri.pathSegments.last != fileName) {
      throw const FormatException('Unexpected macOS installer filename.');
    }
    if (await _freeBytes((await _work()).path) case final free?
        when free < minimumFreeBytes) {
      throw const InsufficientStorageException();
    }
    final dmg = File('${(await _work()).path}/$fileName');
    final partial = File('${dmg.path}.part');
    if (await dmg.exists() && await _hasDigest(dmg, release.sha256)) {
      onProgress?.call(1);
      return dmg;
    }
    if (await partial.exists()) await partial.delete();
    final cancel = CancelToken();
    try {
      await _dio.downloadUri(
        release.downloadUri,
        partial.path,
        cancelToken: cancel,
        options: Options(
          followRedirects: false,
          receiveTimeout: const Duration(seconds: 30),
          validateStatus: (status) => status == 200,
        ),
        onReceiveProgress: (received, total) {
          if (received > maximumDmgBytes) {
            cancel.cancel('Installer exceeds the 256 MB limit.');
            return;
          }
          if (total > 0) onProgress?.call((received / total).clamp(0, 1));
        },
      );
      if (!await _hasDigest(partial, release.sha256)) {
        throw const FormatException('Installer checksum did not match.');
      }
      if (await dmg.exists()) await dmg.delete();
      await partial.rename(dmg.path);
      onProgress?.call(1);
      return dmg;
    } finally {
      if (await partial.exists()) await partial.delete();
    }
  }

  /// Takes the app out of the DMG into a private folder and checks it: intact
  /// signature, same bundle identifier and Apple team as the running app, and
  /// accepted by Gatekeeper (notarized). Returns the staged app.
  Future<Directory> stage(File dmg) async {
    final work = await _work();
    final mount = Directory('${work.path}/mount');
    final staged = Directory('${work.path}/${MacOsUpdateInstaller.bundleName}');
    if (await mount.exists()) await mount.delete(recursive: true);
    if (await staged.exists()) await staged.delete(recursive: true);
    await mount.create(recursive: true);
    try {
      await _must('hdiutil', [
        'attach',
        '-nobrowse',
        '-readonly',
        '-noverify',
        '-mountpoint',
        mount.path,
        dmg.path,
      ], 'The update could not be opened.');
      final inside = Directory('${mount.path}/$bundleName');
      if (!await inside.exists()) {
        throw const MacUpdateException('The update does not contain the app.');
      }
      await _must('ditto', [
        inside.path,
        staged.path,
      ], 'The update could not be copied.');
    } finally {
      await _run('hdiutil', ['detach', '-force', mount.path]);
      if (await mount.exists()) {
        try {
          await mount.delete();
        } on FileSystemException {
          // Still mounted for a moment: the next run clears it.
        }
      }
    }
    await verify(staged);
    return staged;
  }

  /// Throws unless [app] is a valid, notarized app from our own team.
  Future<void> verify(Directory app) async {
    await _must('codesign', [
      '--verify',
      '--deep',
      '--strict',
      app.path,
    ], 'The update is not correctly signed.');
    final candidate = await _signature(app.path);
    final running = await _signature(appBundle);
    if (candidate == null || running == null) {
      throw const MacUpdateException('The update is not signed by ThinkSwift.');
    }
    if (candidate.teamId != running.teamId ||
        candidate.identifier != running.identifier) {
      throw const MacUpdateException('The update is not signed by ThinkSwift.');
    }
    await _must('spctl', [
      '--assess',
      '--type',
      'execute',
      app.path,
    ], 'macOS does not accept this update.');
  }

  /// Stages and verifies the downloaded DMG, hands over to the helper and
  /// quits. The helper waits for the app to exit, swaps the apps and reopens.
  Future<void> install(
    DesktopRelease release, {
    void Function(double progress)? onProgress,
    Future<bool> Function()? canInstall,
  }) async {
    final dmg = await prepare(release, onProgress: onProgress);
    if (!await canReplaceItself()) {
      throw const MacUpdateException(
        'VoipCloud cannot replace itself in this folder. Download the new '
        'version from the website instead.',
      );
    }
    final staged = await stage(dmg);
    final signature = await _signature(staged.path);
    if (signature == null) {
      throw const MacUpdateException('The update is not signed by ThinkSwift.');
    }
    if (canInstall != null && !await canInstall()) {
      throw StateError('Finish the current call before installing an update.');
    }
    final work = await _work();
    final script = File('${work.path}/install-update.sh');
    await script.writeAsString(helperScript);
    await _run('chmod', ['700', script.path]);
    await Process.start('/bin/bash', [
      script.path,
      '${_processId ?? pid}',
      appBundle,
      staged.path,
      '${work.path}/Previous',
      signature.teamId,
    ], mode: ProcessStartMode.detached);
    await _channel.invokeMethod<void>('quit');
  }

  Future<AppSignature?> _signature(String path) async {
    final result = await _run('codesign', ['-dv', path]);
    // codesign writes its description to stderr.
    return AppSignature.parse('${result.stderr}\n${result.stdout}');
  }

  Future<void> _must(
    String executable,
    List<String> arguments,
    String failure,
  ) async {
    final result = await _run(executable, arguments);
    if (result.exitCode != 0) throw MacUpdateException(failure);
  }

  Future<int?> _freeBytes(String path) async {
    try {
      final result = await _run('df', ['-k', path]);
      final lines = '${result.stdout}'.trim().split('\n');
      if (lines.length < 2) return null;
      final columns = lines.last.trim().split(RegExp(r'\s+'));
      final kilobytes = int.tryParse(columns.length > 3 ? columns[3] : '');
      return kilobytes == null ? null : kilobytes * 1024;
    } on ProcessException {
      return null;
    }
  }

  Future<bool> _hasDigest(File file, String expected) async {
    if (!await file.exists()) return false;
    final size = await file.length();
    if (size == 0 || size > maximumDmgBytes) return false;
    final actual = await sha256.bind(file.openRead()).first;
    return actual.toString().toLowerCase() == expected.toLowerCase();
  }

  /// Runs after the app has quit (arguments: process id, installed app, staged
  /// app, backup folder, Apple team id). Keeps a copy of the old app and puts it
  /// back if anything fails or the new app does not stay running.
  static const String helperScript = r'''#!/bin/bash
PID="$1"; TARGET="$2"; STAGED="$3"; BACKUP="$4"; TEAM="$5"
mkdir -p "$BACKUP"
exec >>"$BACKUP/update.log" 2>&1
echo "== update $(date)"
reopen() { /usr/bin/open "$TARGET"; }

for _ in $(seq 1 120); do kill -0 "$PID" 2>/dev/null || break; sleep 1; done
if kill -0 "$PID" 2>/dev/null; then echo "app did not quit"; exit 2; fi

# Check the staged app again right before using it.
codesign --verify --deep --strict "$STAGED" || { echo "bad signature"; reopen; exit 3; }
[ "$(codesign -dv "$STAGED" 2>&1 | sed -n 's/^TeamIdentifier=//p')" = "$TEAM" ] \
  || { echo "wrong team"; reopen; exit 4; }

NEW="${TARGET}.new"
rm -rf "$NEW"
ditto "$STAGED" "$NEW" || { echo "copy failed"; rm -rf "$NEW"; reopen; exit 5; }
rm -rf "$BACKUP/VoipCloud.app"
mv "$TARGET" "$BACKUP/VoipCloud.app" || { echo "could not move old app"; rm -rf "$NEW"; reopen; exit 6; }
if ! mv "$NEW" "$TARGET"; then
  echo "could not place new app"; mv "$BACKUP/VoipCloud.app" "$TARGET"; reopen; exit 7
fi
reopen
sleep 20
if pgrep -f "$TARGET/Contents/MacOS/" >/dev/null; then
  echo "updated"; rm -rf "$STAGED"; exit 0
fi
echo "new version did not stay running: restoring the old one"
rm -rf "$TARGET"; mv "$BACKUP/VoipCloud.app" "$TARGET"; reopen; exit 8
''';
}
