import 'package:flutter_test/flutter_test.dart';
import 'package:phone_app/core/updates/auto_update.dart';
import 'package:phone_app/core/updates/desktop_update.dart';

void main() {
  final release = DesktopRelease(
    version: '1.0.1',
    build: 46,
    downloadUri: Uri.parse('https://updates.example.test/a.msi'),
    sha256: 'a' * 64,
    releaseNotes: '',
  );

  AutoUpdateScheduler scheduler({
    required DateTime Function() now,
    required List<DesktopRelease> prepared,
    List<DesktopRelease>? scheduled,
    bool overnight = true,
    bool enabled = true,
    bool inCall = false,
    DesktopRelease? available,
    bool failFirst = false,
  }) {
    var attempts = 0;
    return AutoUpdateScheduler(
      isEnabled: () async => enabled,
      currentUpdate: () => available ?? release,
      hasActiveCall: () async => inCall,
      prepare: (r) async {
        attempts++;
        if (failFirst && attempts == 1) throw StateError('network');
        prepared.add(r);
      },
      overnightAvailable: () async => overnight,
      scheduleInstall: (r) async => scheduled?.add(r),
      now: now,
    );
  }

  test('only runs from 23:00 to 23:59', () {
    expect(AutoUpdateWindow.contains(DateTime(2026, 11, 26, 22, 59)), isFalse);
    expect(AutoUpdateWindow.contains(DateTime(2026, 11, 26, 23, 0)), isTrue);
    expect(AutoUpdateWindow.contains(DateTime(2026, 11, 26, 23, 59)), isTrue);
    expect(AutoUpdateWindow.contains(DateTime(2026, 11, 27, 0, 0)), isFalse);
  });

  test('prepares once per night, not outside the window', () async {
    final prepared = <DesktopRelease>[];
    var now = DateTime(2026, 11, 26, 22, 30);
    final s = scheduler(now: () => now, prepared: prepared);

    expect(await s.tick(), isFalse);
    now = DateTime(2026, 11, 26, 23, 5);
    expect(await s.tick(), isTrue);
    now = DateTime(2026, 11, 26, 23, 10);
    expect(await s.tick(), isFalse);
    expect(prepared, hasLength(1));
    now = DateTime(2026, 11, 27, 23, 5);
    expect(await s.tick(), isTrue);
    expect(prepared, hasLength(2));
  });

  test('does nothing when off, during a call, or with no update', () async {
    final now = DateTime(2026, 11, 26, 23, 5);
    final prepared = <DesktopRelease>[];
    expect(
      await scheduler(
        now: () => now,
        prepared: prepared,
        enabled: false,
      ).tick(),
      isFalse,
    );
    expect(
      await scheduler(now: () => now, prepared: prepared, inCall: true).tick(),
      isFalse,
    );
    final none = AutoUpdateScheduler(
      isEnabled: () async => true,
      currentUpdate: () => null,
      hasActiveCall: () async => false,
      prepare: (r) async => prepared.add(r),
      overnightAvailable: () async => true,
      scheduleInstall: (r) async {},
      now: () => now,
    );
    expect(await none.tick(), isFalse);
    expect(prepared, isEmpty);
  });

  test('hands the download to the overnight task from 23:20, once', () async {
    final prepared = <DesktopRelease>[];
    final scheduled = <DesktopRelease>[];
    var now = DateTime(2026, 11, 26, 23, 5);
    final s = scheduler(
      now: () => now,
      prepared: prepared,
      scheduled: scheduled,
    );

    expect(await s.tick(), isTrue); // downloads
    now = DateTime(2026, 11, 26, 23, 15);
    await s.tick();
    expect(scheduled, isEmpty);
    now = DateTime(2026, 11, 26, 23, 22);
    await s.tick();
    now = DateTime(2026, 11, 26, 23, 27);
    await s.tick();
    expect(scheduled, hasLength(1));
  });

  test('without the overnight task nothing is closed or scheduled', () async {
    final scheduled = <DesktopRelease>[];
    var now = DateTime(2026, 11, 26, 23, 5);
    final s = scheduler(
      now: () => now,
      prepared: <DesktopRelease>[],
      scheduled: scheduled,
      overnight: false,
    );
    await s.tick();
    now = DateTime(2026, 11, 26, 23, 24);
    await s.tick();
    expect(scheduled, isEmpty);
  });

  test('a call at 23:20 keeps the app open', () async {
    final scheduled = <DesktopRelease>[];
    var now = DateTime(2026, 11, 26, 23, 5);
    var inCall = false;
    final s = AutoUpdateScheduler(
      isEnabled: () async => true,
      currentUpdate: () => release,
      hasActiveCall: () async => inCall,
      prepare: (r) async {},
      overnightAvailable: () async => true,
      scheduleInstall: (r) async => scheduled.add(r),
      now: () => now,
    );
    await s.tick();
    inCall = true;
    now = DateTime(2026, 11, 26, 23, 24);
    await s.tick();
    expect(scheduled, isEmpty);
    inCall = false;
    now = DateTime(2026, 11, 26, 23, 28);
    await s.tick();
    expect(scheduled, hasLength(1));
  });

  test('shows the installing notice, and hides it if a call starts', () async {
    final notices = <bool>[];
    final scheduled = <DesktopRelease>[];
    var now = DateTime(2026, 11, 26, 23, 5);
    var calls = 0;
    final s = AutoUpdateScheduler(
      isEnabled: () async => true,
      currentUpdate: () => release,
      // The first checks (download, request) see no call; the re-check after
      // the notice sees one.
      hasActiveCall: () async => ++calls == 3,
      prepare: (r) async {},
      overnightAvailable: () async => true,
      scheduleInstall: (r) async => scheduled.add(r),
      showInstallingNotice: notices.add,
      noticeDelay: Duration.zero,
      now: () => now,
    );
    await s.tick(); // downloads
    now = DateTime(2026, 11, 26, 23, 24);
    await s.tick(); // notice shown, call appears, notice hidden
    expect(notices, [true, false]);
    expect(scheduled, isEmpty);
    now = DateTime(2026, 11, 26, 23, 27);
    await s.tick(); // no call: notice stays up while the app closes
    expect(notices, [true, false, true]);
    expect(scheduled, hasLength(1));
  });

  test('retries on the next tick after a failure', () async {
    final prepared = <DesktopRelease>[];
    final now = DateTime(2026, 11, 26, 23, 5);
    final s = scheduler(now: () => now, prepared: prepared, failFirst: true);
    expect(await s.tick(), isFalse);
    expect(await s.tick(), isTrue);
    expect(prepared, hasLength(1));
  });
}
