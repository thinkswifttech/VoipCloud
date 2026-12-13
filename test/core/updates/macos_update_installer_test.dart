import 'dart:io';

import 'package:crypto/crypto.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:phone_app/core/updates/desktop_update.dart';
import 'package:phone_app/core/updates/macos_update_installer.dart';
import 'package:phone_app/core/updates/windows_update_installer.dart';

const _ownSignature =
    'Identifier=com.thinkswift.softphoneapp\nTeamIdentifier=TEAM123456\n';

ProcessResult _ok([String out = '', String err = '']) =>
    ProcessResult(0, 0, out, err);

void main() {
  late Directory directory;
  late List<String> calls;

  setUp(() async {
    directory = await Directory.systemTemp.createTemp('voipcloud-mac-test-');
    calls = [];
  });

  tearDown(() => directory.delete(recursive: true));

  MacOsUpdateInstaller installer({
    Map<String, ProcessResult>? results,
    String teamOfCandidate = 'TEAM123456',
    int freeKilobytes = 10 * 1024 * 1024,
  }) {
    return MacOsUpdateInstaller(
      workDirectory: directory,
      appBundlePath: '${directory.path}/Installed/VoipCloud.app',
      isMacOs: true,
      run: (executable, arguments) async {
        calls.add('$executable ${arguments.join(' ')}');
        if (results != null && results.containsKey(executable)) {
          return results[executable]!;
        }
        if (executable == 'df') {
          return _ok(
            'Filesystem 1K-blocks Used Available Capacity\n'
            '/dev/disk3 1000 1 $freeKilobytes 1%\n',
          );
        }
        if (executable == 'codesign' && arguments.first == '-dv') {
          final team = arguments.last.endsWith('Installed/VoipCloud.app')
              ? 'TEAM123456'
              : teamOfCandidate;
          return _ok(
            '',
            'Identifier=com.thinkswift.softphoneapp\nTeamIdentifier=$team\n',
          );
        }
        return _ok();
      },
    );
  }

  DesktopRelease releaseFor(List<int> bytes) => DesktopRelease(
    version: '1.0.1',
    build: 50,
    downloadUri: Uri.parse(
      'https://updates.example.test/desktop/VoipCloud-1.0.1+50-macos.dmg',
    ),
    sha256: sha256.convert(bytes).toString(),
    releaseNotes: '',
  );

  group('AppSignature.parse', () {
    test('reads identifier and team', () {
      final signature = AppSignature.parse(_ownSignature)!;
      expect(signature.identifier, 'com.thinkswift.softphoneapp');
      expect(signature.teamId, 'TEAM123456');
    });

    test('an app with no team is not accepted', () {
      expect(
        AppSignature.parse('Identifier=a.b\nTeamIdentifier=not set\n'),
        isNull,
      );
      expect(AppSignature.parse('Identifier=a.b\n'), isNull);
      expect(AppSignature.parse(''), isNull);
    });
  });

  group('prepare', () {
    test('uses a cached DMG whose checksum matches', () async {
      const bytes = [1, 2, 3, 4];
      await File(
        '${directory.path}/VoipCloud-1.0.1+50-macos.dmg',
      ).writeAsBytes(bytes);
      final file = await installer().prepare(releaseFor(bytes));
      expect(file.path, endsWith('VoipCloud-1.0.1+50-macos.dmg'));
    });

    test('rejects an unexpected file name before downloading', () async {
      final release = DesktopRelease(
        version: '1.0.1',
        build: 50,
        downloadUri: Uri.parse('https://updates.example.test/d/evil.dmg'),
        sha256: 'a' * 64,
        releaseNotes: '',
      );
      await expectLater(
        installer().prepare(release),
        throwsA(isA<FormatException>()),
      );
    });

    test('stops when the disk is nearly full', () async {
      await expectLater(
        installer(freeKilobytes: 100 * 1024).prepare(releaseFor([1])),
        throwsA(isA<InsufficientStorageException>()),
      );
    });
  });

  group('verify', () {
    test('accepts an app from the same team and identifier', () async {
      await installer().verify(
        Directory('${directory.path}/New/VoipCloud.app'),
      );
      expect(calls.any((c) => c.startsWith('spctl')), isTrue);
    });

    test('rejects an app from another team', () async {
      await expectLater(
        installer(
          teamOfCandidate: 'OTHER99999',
        ).verify(Directory('${directory.path}/New/VoipCloud.app')),
        throwsA(isA<MacUpdateException>()),
      );
    });

    test('rejects a broken signature', () async {
      await expectLater(
        installer(
          results: {'codesign': ProcessResult(0, 1, '', 'invalid signature')},
        ).verify(Directory('${directory.path}/New/VoipCloud.app')),
        throwsA(isA<MacUpdateException>()),
      );
    });

    test('rejects an app that Gatekeeper does not accept', () async {
      await expectLater(
        installer(
          results: {'spctl': ProcessResult(0, 3, '', 'rejected')},
        ).verify(Directory('${directory.path}/New/VoipCloud.app')),
        throwsA(isA<MacUpdateException>()),
      );
    });
  });

  test('canReplaceItself needs a writable folder', () async {
    final folder = Directory('${directory.path}/Installed');
    await folder.create();
    expect(await installer().canReplaceItself(), isTrue);
    await folder.delete(recursive: true);
    expect(await installer().canReplaceItself(), isFalse);
  });

  test('the helper script restores the old app on failure', () {
    const script = MacOsUpdateInstaller.helperScript;
    expect(script, contains('codesign --verify --deep --strict "\$STAGED"'));
    expect(script, contains('restoring the old one'));
    expect(script, contains('mv "\$BACKUP/VoipCloud.app" "\$TARGET"'));
  });
}
