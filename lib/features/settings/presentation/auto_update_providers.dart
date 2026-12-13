import 'dart:async';
import 'dart:io' show Platform;

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../../core/updates/auto_update.dart';
import '../../../core/updates/desktop_update.dart';
import '../../../core/updates/macos_update_installer.dart';
import '../../../core/updates/windows_update_installer.dart';
import '../../session/presentation/session_controller.dart';

/// Starts the nightly update check while the app runs. Watch it once at
/// startup; it does nothing in App Store builds and on mobile.
final autoUpdateSchedulerProvider = Provider<Timer?>((ref) {
  final macDirect = Platform.isMacOS && kDirectDistribution;
  if (!Platform.isWindows && !macDirect) return null;
  Future<bool> inCall() => ref.read(sipServiceProvider).hasActiveCall();
  final scheduler = AutoUpdateScheduler(
    isEnabled: () => ref.read(autoUpdateEnabledProvider.future),
    currentUpdate: () {
      final result = ref.read(desktopUpdateProvider).value;
      return result?.status == DesktopUpdateStatus.available
          ? result!.release
          : null;
    },
    hasActiveCall: inCall,
    prepare: (release) => macDirect
        ? MacOsUpdateInstaller().prepare(release)
        : WindowsUpdateInstaller().prepare(release),
    // Both replace themselves when their own folder is writable by the user
    // (per-user install), so no administrator approval is ever needed.
    overnightAvailable: () => macDirect
        ? MacOsUpdateInstaller().canReplaceItself()
        : WindowsUpdateInstaller().canUpdateWithoutPrompt(),
    showInstallingNotice: (visible) =>
        ref.read(updateInstallingNoticeProvider.notifier).set(visible),
    scheduleInstall: (release) => macDirect
        ? MacOsUpdateInstaller().install(
            release,
            canInstall: () async => !await inCall(),
          )
        : WindowsUpdateInstaller().install(
            release,
            canInstall: () async => !await inCall(),
          ),
  );
  final timer = Timer.periodic(
    const Duration(minutes: 5),
    (_) => unawaited(scheduler.tick()),
  );
  ref.onDispose(timer.cancel);
  return timer;
});
