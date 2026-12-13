import 'dart:io' show Platform;

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../../core/updates/desktop_update.dart';
import '../../../core/updates/macos_update_installer.dart';
import '../../../core/updates/windows_update_installer.dart';
import '../../session/presentation/session_controller.dart';

class ManualUpdateState {
  const ManualUpdateState({this.busy = false, this.progress, this.error});

  final bool busy;

  /// 0..1 while downloading; null while preparing.
  final double? progress;
  final String? error;
}

/// Runs a user-started update. It lives outside the Settings page, so the
/// download keeps going and its progress stays visible when the user leaves.
final manualUpdateProvider =
    NotifierProvider<ManualUpdateController, ManualUpdateState>(
      ManualUpdateController.new,
    );

class ManualUpdateController extends Notifier<ManualUpdateState> {
  @override
  ManualUpdateState build() => const ManualUpdateState();

  Future<void> install(DesktopRelease release) async {
    if (state.busy) return;
    state = const ManualUpdateState(busy: true);
    try {
      void onProgress(double value) =>
          state = ManualUpdateState(busy: true, progress: value);
      Future<bool> canInstall() async =>
          !await ref.read(sipServiceProvider).hasActiveCall();
      if (Platform.isMacOS) {
        await MacOsUpdateInstaller().install(
          release,
          onProgress: onProgress,
          canInstall: canInstall,
        );
      } else {
        await WindowsUpdateInstaller().install(
          release,
          onProgress: onProgress,
          canInstall: canInstall,
        );
      }
      state = const ManualUpdateState();
    } catch (error) {
      state = ManualUpdateState(
        error: error is InsufficientStorageException
            ? 'There is not enough free disk space for the update. '
                  'Free up about 500 MB and try again.'
            : "Couldn't install the update. Please try again.",
      );
    }
  }
}
