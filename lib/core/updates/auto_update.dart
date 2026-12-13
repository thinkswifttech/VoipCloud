import 'dart:async';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../storage/storage_providers.dart';
import 'desktop_update.dart';

/// Automatic updates run in this local-time window (23:00 to 23:59), so the
/// update happens when the phone is least likely to be needed.
class AutoUpdateWindow {
  const AutoUpdateWindow._();

  static const startHour = 23;

  static bool contains(DateTime now) => now.hour == startHour;

  /// From 23:20 the app hands the update to the overnight task (which runs at
  /// 23:30) and closes, so calls keep working until shortly before.
  static bool inInstallRequestWindow(DateTime now) =>
      now.hour == startHour && now.minute >= 20 && now.minute < 30;

  /// One attempt per calendar day, however many checks fall in the window.
  static String dayKey(DateTime now) =>
      '${now.year}-${now.month.toString().padLeft(2, '0')}-'
      '${now.day.toString().padLeft(2, '0')}';
}

const _enabledKey = 'desktop_auto_update_enabled';

/// True while the app is about to close to install an update.
final updateInstallingNoticeProvider =
    NotifierProvider<UpdateInstallingNotice, bool>(UpdateInstallingNotice.new);

class UpdateInstallingNotice extends Notifier<bool> {
  @override
  bool build() => false;

  void set(bool visible) => state = visible;
}

/// "Install updates automatically": on unless the user turns it off.
final autoUpdateEnabledProvider =
    AsyncNotifierProvider<AutoUpdateEnabledController, bool>(
      AutoUpdateEnabledController.new,
    );

class AutoUpdateEnabledController extends AsyncNotifier<bool> {
  @override
  Future<bool> build() async {
    final stored = await ref.read(secureStorageProvider).read(_enabledKey);
    return stored != 'false';
  }

  Future<void> set(bool enabled) async {
    state = AsyncData(enabled);
    await ref.read(secureStorageProvider).write(_enabledKey, '$enabled');
  }
}

/// Downloads and verifies an available update in the nightly window. Nothing
/// is installed here; the verified installer is ready for the install step.
class AutoUpdateScheduler {
  AutoUpdateScheduler({
    required this.isEnabled,
    required this.currentUpdate,
    required this.hasActiveCall,
    required this.prepare,
    required this.overnightAvailable,
    required this.scheduleInstall,
    this.showInstallingNotice = _ignoreNotice,
    this.noticeDelay = const Duration(seconds: 10),
    DateTime Function()? now,
  }) : _now = now ?? DateTime.now;

  static void _ignoreNotice(bool visible) {}

  final Future<bool> Function() isEnabled;
  final DesktopRelease? Function() currentUpdate;
  final Future<bool> Function() hasActiveCall;
  final Future<void> Function(DesktopRelease release) prepare;
  final Future<bool> Function() overnightAvailable;
  final Future<void> Function(DesktopRelease release) scheduleInstall;

  /// Shows or hides the "installing an update" banner.
  final void Function(bool visible) showInstallingNotice;

  /// How long the banner is on screen before the app closes.
  final Duration noticeDelay;
  final DateTime Function() _now;

  String? _preparedOn;
  String? _requestedOn;
  bool _running = false;

  /// Called every few minutes. Returns true when an update was prepared.
  Future<bool> tick() async {
    final now = _now();
    final day = AutoUpdateWindow.dayKey(now);
    if (_running || !AutoUpdateWindow.contains(now)) return false;
    final release = currentUpdate();
    if (release == null || !await isEnabled()) return false;
    if (await hasActiveCall()) return false;
    _running = true;
    try {
      if (_preparedOn != day) {
        await prepare(release);
        _preparedOn = day;
        return true;
      }
      // Downloaded earlier tonight: from 23:20 ask the overnight task to
      // install it, once, when this install has the task.
      if (_requestedOn != day &&
          AutoUpdateWindow.inInstallRequestWindow(now) &&
          await overnightAvailable()) {
        // Tell the user first, then check for a call once more: one may have
        // started while the banner was showing.
        showInstallingNotice(true);
        await Future<void>.delayed(noticeDelay);
        if (await hasActiveCall()) {
          showInstallingNotice(false);
          return false;
        }
        _requestedOn = day;
        await scheduleInstall(release);
      }
      return false;
    } catch (_) {
      showInstallingNotice(false);
      // Try again on the next tick while the window is open.
      return false;
    } finally {
      _running = false;
    }
  }
}
