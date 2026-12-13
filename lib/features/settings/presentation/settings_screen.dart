import 'dart:async';
import 'dart:io' show Platform;

import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:go_router/go_router.dart';
import 'package:url_launcher/url_launcher.dart';

import '../../../core/app_version_provider.dart';
import '../../../core/config/app_config.dart';
import '../../../core/updates/auto_update.dart';
import '../../../core/updates/desktop_update.dart';
import '../../../app/router/route_names.dart';
import '../../../app/theme/app_theme.dart';
import '../../../shared/icons/app_icons.dart';
import '../../../shared/widgets/app_brand_icon.dart';
import '../../../shared/widgets/app_card.dart';
import '../../../shared/widgets/page_content.dart';
import '../../../shared/widgets/responsive.dart';
import '../../../shared/widgets/status_pill.dart';
import '../../../voip/platform/android_background_permissions.dart';
import '../../../voip/platform/voip_platform_channel.dart';
import '../../calls/domain/audio_output_route.dart';
import '../../calls/presentation/audio_route_picker.dart';
import '../../session/presentation/session_controller.dart';
import '../../sip/domain/sip_registration_state.dart';
import '../../sip/presentation/calling_status_text.dart';
import 'calling_network_section.dart';
import 'liblinphone_attribution.dart';
import '../application/manual_update_controller.dart';
import 'settings_controller.dart';
import 'windows_always_on_top_tile.dart';

class SettingsScreen extends ConsumerStatefulWidget {
  const SettingsScreen({
    super.key,
    this.showAccountsCard,
    this.showCallingNetworkCard,
  });

  /// Default to the build flags; tests turn the optional cards on to check
  /// that Appearance and About still show.
  final bool? showAccountsCard;
  final bool? showCallingNetworkCard;

  @override
  ConsumerState<SettingsScreen> createState() => _SettingsScreenState();
}

class _SettingsScreenState extends ConsumerState<SettingsScreen> {
  bool _isResetting = false;

  @override
  Widget build(BuildContext context) {
    final session = ref.watch(sessionControllerProvider).value;
    final settings = ref.watch(settingsControllerProvider);
    final sip = session?.sipConfig;
    final registration = ref.watch(sipRegistrationStateProvider);

    return PageContent(
      child: LayoutBuilder(
        builder: (context, constraints) {
          final theme = Theme.of(context);
          final expanded = ResponsiveBreakpoints.isExpanded(
            constraints.maxWidth,
          );
          final cards = [
            AppCard(
              title: 'Account',
              subtitle: 'Signed-in user',
              child: AppInfoTile(
                icon: AppIcons.contact,
                title: session?.user.fullName ?? 'No active session',
                subtitle: session?.user.email ?? 'Softphone user',
              ),
            ),
            AppCard(
              title: 'Calling',
              subtitle: 'Connection status and diagnostics',
              child: Column(
                children: [
                  registration.when(
                    data: (state) => AppInfoTile(
                      icon: AppIcons.initialize,
                      title: sip == null
                          ? 'Calling not configured'
                          : CallingStatusText.title(
                              state.status,
                              reconnecting: state.reconnecting,
                            ),
                      subtitle: sip == null
                          ? 'No calling account configured'
                          : CallingStatusText.description(
                              state.status,
                              reconnecting: state.reconnecting,
                            ),
                      trailing: StatusPill(
                        label: CallingStatusText.label(
                          state.status,
                          reconnecting: state.reconnecting,
                        ).toUpperCase(),
                        color: _registrationColor(context, state.status),
                      ),
                    ),
                    loading: () => const AppInfoTile(
                      icon: AppIcons.initialize,
                      title: 'Checking calling status',
                      subtitle: 'Waiting for calling status',
                    ),
                    error: (_, _) => const AppInfoTile(
                      icon: AppIcons.warning,
                      title: 'Calling status unavailable',
                      subtitle: 'Open diagnostics for details',
                    ),
                  ),
                  const Divider(),
                  AppInfoTile(
                    icon: AppIcons.configure,
                    title: 'Diagnostics',
                    subtitle: 'Registration and setup status',
                    trailing: IconButton(
                      tooltip: 'SIP diagnostics',
                      icon: const Icon(AppIcons.chevronRight),
                      onPressed: () => context.go(RoutePaths.sipDiagnostics),
                    ),
                  ),
                  const Divider(),
                  AppInfoTile(
                    icon: AppIcons.sipLogs,
                    title: 'SIP logs',
                    subtitle: settings.voipDebugLogsEnabled
                        ? 'Logging enabled'
                        : 'Capture registration and call diagnostics',
                    trailing: Row(
                      mainAxisSize: MainAxisSize.min,
                      children: [
                        Switch.adaptive(
                          value: settings.voipDebugLogsEnabled,
                          onChanged: (value) {
                            ref
                                .read(settingsControllerProvider.notifier)
                                .setVoipDebugLogsEnabled(enabled: value);
                          },
                        ),
                        IconButton(
                          tooltip: 'Open SIP logs',
                          icon: const Icon(AppIcons.chevronRight),
                          onPressed: () => context.go(RoutePaths.sipLogs),
                        ),
                      ],
                    ),
                  ),
                  if (Platform.isAndroid) ...[
                    const Divider(),
                    const _AndroidBackgroundPermissionTile(),
                    const Divider(),
                    const _AndroidFullScreenCallTile(),
                  ],
                  const Divider(),
                  AppInfoTile(
                    icon: AppIcons.speakerOn,
                    title: Platform.isWindows || Platform.isMacOS
                        ? 'Audio devices'
                        : 'Audio settings',
                    subtitle: Platform.isWindows || Platform.isMacOS
                        ? 'Choose devices and adjust call sounds'
                        : 'Adjust call waiting alert',
                    trailing: IconButton(
                      tooltip: Platform.isWindows || Platform.isMacOS
                          ? 'Choose audio devices'
                          : 'Open audio settings',
                      icon: const Icon(AppIcons.chevronRight),
                      onPressed: () => showAudioRoutePicker(
                        context: context,
                        ref: ref,
                        selectedRoute: AudioOutputRoute.speaker,
                        choosingDefaults: true,
                      ),
                    ),
                  ),
                ],
              ),
            ),
            if (widget.showAccountsCard ?? multiAccountAvailable)
              AppCard(
                title: 'Accounts',
                subtitle:
                    'Add a second account and choose which one to call from',
                child: AppInfoTile(
                  icon: AppIcons.account,
                  title: 'Manage accounts',
                  subtitle: 'Names, colours and the account for new calls',
                  trailing: const Icon(AppIcons.chevronRight),
                  onTap: () => context.push(RoutePaths.accounts),
                ),
              ),
            if (widget.showCallingNetworkCard ?? callingNetworkAvailable)
              const AppCard(
                title: 'Calling network',
                subtitle: 'Choose the connection calls use',
                child: CallingNetworkSection(),
              ),
          ];

          final appearanceCard = AppCard(
            title: 'Appearance',
            subtitle: 'Choose how the app follows your display',
            child: SizedBox(
              width: double.infinity,
              child: SegmentedButton<AppThemeMode>(
                style: AppTheme.segmentedButtonStyle(theme),
                segments: const [
                  ButtonSegment(
                    value: AppThemeMode.system,
                    icon: Icon(AppIcons.themeSystem),
                    label: Text('System'),
                  ),
                  ButtonSegment(
                    value: AppThemeMode.light,
                    icon: Icon(AppIcons.themeLight),
                    label: Text('Light'),
                  ),
                  ButtonSegment(
                    value: AppThemeMode.dark,
                    icon: Icon(AppIcons.themeDark),
                    label: Text('Dark'),
                  ),
                ],
                selected: {settings.themeMode},
                onSelectionChanged: (selection) {
                  ref
                      .read(settingsControllerProvider.notifier)
                      .setThemeMode(selection.first);
                },
              ),
            ),
          );
          final aboutCard = const AppCard(
            title: 'About',
            subtitle: 'App information',
            child: _AboutSection(),
          );

          return Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              if (expanded)
                Row(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    Expanded(child: cards[0]),
                    const SizedBox(width: 16),
                    Expanded(child: cards[1]),
                  ],
                )
              else ...[
                cards[0],
                const SizedBox(height: 16),
                cards[1],
              ],
              // Optional cards (Accounts, Calling network) come before Appearance;
              // draw whatever is there instead of fixed positions.
              for (final card in cards.skip(2)) ...[
                const SizedBox(height: 16),
                card,
              ],
              const SizedBox(height: 16),
              appearanceCard,
              if (Platform.isWindows) ...[
                const SizedBox(height: 16),
                const AppCard(title: 'Window', child: WindowsAlwaysOnTopTile()),
              ],
              const SizedBox(height: 16),
              aboutCard,
              const SizedBox(height: 16),
              AppCard(
                title: 'Device',
                subtitle: 'Reset this app when you need to activate it again',
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: [
                    Align(
                      alignment: Alignment.centerLeft,
                      child: OutlinedButton.icon(
                        onPressed: _isResetting ? null : _resetApp,
                        icon: _isResetting
                            ? const SizedBox.square(
                                dimension: 18,
                                child: CircularProgressIndicator(
                                  strokeWidth: 2,
                                ),
                              )
                            : const Icon(AppIcons.logout),
                        label: Text(
                          _isResetting ? 'Resetting app…' : 'Reset this app',
                        ),
                      ),
                    ),
                    const SizedBox(height: 10),
                    Text(
                      'Warning: you will lose everything on this device and '
                      'will have to register again with a QR code or setup link.',
                      style: Theme.of(context).textTheme.bodyMedium?.copyWith(
                        color: Theme.of(context).colorScheme.error,
                        height: 1.4,
                      ),
                    ),
                  ],
                ),
              ),
            ],
          );
        },
      ),
    );
  }

  Future<void> _resetApp() async {
    if (_isResetting) return;
    setState(() => _isResetting = true);
    try {
      await ref.read(sessionControllerProvider.notifier).revokeDeviceAndReset();
      if (mounted) {
        context.go(RoutePaths.provisioning);
      }
    } catch (_) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(
            content: Text(
              'Unable to finish resetting this device. Please try again.',
            ),
          ),
        );
      }
    } finally {
      if (mounted) {
        setState(() => _isResetting = false);
      }
    }
  }

  Color _registrationColor(BuildContext context, SipRegistrationStatus status) {
    return switch (status) {
      SipRegistrationStatus.registered => const Color(0xFF16A34A),
      SipRegistrationStatus.failed => Theme.of(context).colorScheme.error,
      SipRegistrationStatus.registering ||
      SipRegistrationStatus.configuring => const Color(0xFFD97706),
      SipRegistrationStatus.uninitialized ||
      SipRegistrationStatus.unregistered => Theme.of(
        context,
      ).colorScheme.primary,
    };
  }
}

class _AndroidBackgroundPermissionTile extends StatefulWidget {
  const _AndroidBackgroundPermissionTile();

  @override
  State<_AndroidBackgroundPermissionTile> createState() =>
      _AndroidBackgroundPermissionTileState();
}

class _AndroidBackgroundPermissionTileState
    extends State<_AndroidBackgroundPermissionTile> {
  static const _platformChannel = VoipPlatformChannel();
  bool _loading = true;
  AndroidBackgroundStatus _status = const AndroidBackgroundStatus();

  @override
  void initState() {
    super.initState();
    unawaited(_refreshStatus());
  }

  Future<void> _refreshStatus() async {
    final status = await _platformChannel.getBackgroundStatus();
    if (!mounted) {
      return;
    }
    setState(() {
      _status = status;
      _loading = false;
    });
  }

  Future<void> _openSettings() async {
    await openAndroidBackgroundPermissionSettings(
      platformChannel: _platformChannel,
    );
    await _refreshStatus();
  }

  @override
  Widget build(BuildContext context) {
    final subtitle = _loading
        ? 'Checking battery optimization status'
        : _status.isAllowed
        ? 'Background restrictions are disabled for Softphone'
        : _status.isRestricted
        ? 'Android is restricting VoipCloud in the background. Open Battery '
              'and allow background activity (Unrestricted).'
        : 'Allow unrestricted background activity for reliable incoming calls';

    return AppInfoTile(
      icon: AppIcons.warning,
      title: 'Background activity',
      subtitle: subtitle,
      trailing: _loading
          ? const SizedBox(
              width: 20,
              height: 20,
              child: CircularProgressIndicator(strokeWidth: 2),
            )
          : _status.isAllowed
          ? StatusPill(label: 'ALLOWED', color: const Color(0xFF16A34A))
          : TextButton(onPressed: _openSettings, child: const Text('Allow')),
    );
  }
}

class _AndroidFullScreenCallTile extends StatefulWidget {
  const _AndroidFullScreenCallTile();

  @override
  State<_AndroidFullScreenCallTile> createState() =>
      _AndroidFullScreenCallTileState();
}

class _AndroidFullScreenCallTileState extends State<_AndroidFullScreenCallTile>
    with WidgetsBindingObserver {
  static const _platformChannel = VoipPlatformChannel();
  bool _loading = true;
  bool _allowed = true;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    unawaited(_refreshStatus());
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.resumed) {
      unawaited(_refreshStatus());
    }
  }

  Future<void> _refreshStatus() async {
    final allowed = await _platformChannel.canUseFullScreenIntent();
    if (!mounted) {
      return;
    }
    setState(() {
      _allowed = allowed;
      _loading = false;
    });
  }

  Future<void> _openSettings() async {
    await _platformChannel.requestFullScreenIntentPermission();
  }

  @override
  Widget build(BuildContext context) {
    final subtitle = _loading
        ? 'Checking incoming call display access'
        : _allowed
        ? 'Incoming calls can appear over the lock screen'
        : 'Allow full-screen notifications for locked-screen calls';

    return AppInfoTile(
      icon: AppIcons.callIncoming,
      title: 'Full-screen incoming calls',
      subtitle: subtitle,
      trailing: _loading
          ? const SizedBox(
              width: 20,
              height: 20,
              child: CircularProgressIndicator(strokeWidth: 2),
            )
          : _allowed
          ? StatusPill(label: 'ALLOWED', color: const Color(0xFF16A34A))
          : TextButton(onPressed: _openSettings, child: const Text('Allow')),
    );
  }
}

class _AboutSection extends ConsumerStatefulWidget {
  const _AboutSection();

  @override
  ConsumerState<_AboutSection> createState() => _AboutSectionState();
}

class _AboutSectionState extends ConsumerState<_AboutSection> {
  bool _checkingLatest = false;

  Future<void> _checkForUpdates() async {
    await ref.read(desktopUpdateProvider.notifier).check();
    if (!mounted) return;
    if (ref.read(desktopUpdateProvider).hasError) {
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text(
            'Unable to check for updates. Check your connection and try again.',
          ),
        ),
      );
    }
  }

  Future<void> _startUpdate(DesktopRelease release) async {
    // Reassigned below once the newest release is fetched.
    final macDirect = Platform.isMacOS && kDirectDistribution;
    if (!Platform.isWindows && !macDirect) {
      final launched = await ref.read(desktopUpdateLauncherProvider)(
        release.downloadUri,
      );
      if (!launched && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('Unable to open the update download.')),
        );
      }
      return;
    }
    if (ref.read(manualUpdateProvider).busy || _checkingLatest) return;
    if (await ref.read(sipServiceProvider).hasActiveCall()) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('Finish your call before updating.')),
        );
      }
      return;
    }
    // A newer build may have been published since the last check: always
    // install what the server offers now, not the version shown on screen.
    setState(() => _checkingLatest = true);
    DesktopRelease? latest;
    try {
      latest =
          (await ref.read(desktopUpdateProvider.notifier).latest()).release;
    } catch (_) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(
            content: Text(
              'Unable to check for updates. Check your connection and try again.',
            ),
          ),
        );
      }
    } finally {
      if (mounted) setState(() => _checkingLatest = false);
    }
    if (latest == null || !mounted) return;
    release = latest;
    final confirmed = await showDialog<bool>(
      context: context,
      builder: (dialogContext) => AlertDialog(
        title: const Text('Update VoipCloud?'),
        content: Text(
          'Version ${release.version} (build ${release.build}) will be '
          'downloaded and verified. VoipCloud will close during installation, '
          'then reopen.${macDirect ? '' : ' Windows may ask for administrator permission.'}',
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(dialogContext, false),
            child: const Text('Cancel'),
          ),
          FilledButton(
            onPressed: () => Navigator.pop(dialogContext, true),
            child: const Text('Update and restart'),
          ),
        ],
      ),
    );
    if (confirmed != true) return;
    // Runs outside this page, so the user can leave Settings while it downloads.
    unawaited(ref.read(manualUpdateProvider.notifier).install(release));
  }

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    final update = ref.watch(desktopUpdateProvider);
    final manual = ref.watch(manualUpdateProvider);
    ref.listen(manualUpdateProvider.select((s) => s.error), (_, error) {
      if (error != null) {
        ScaffoldMessenger.of(
          context,
        ).showSnackBar(SnackBar(content: Text(error)));
      }
    });
    final versionLabel = ref
        .watch(appVersionLabelProvider)
        .maybeWhen(data: (label) => label, orElse: () => 'Version');

    return Column(
      children: [
        Row(
          children: [
            const AppBrandIcon(size: 52, circular: false),
            const SizedBox(width: 14),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Text(
                    'VoipCloud',
                    style: theme.textTheme.titleMedium?.copyWith(
                      fontWeight: FontWeight.w700,
                    ),
                  ),
                  const SizedBox(height: 4),
                  Text(
                    versionLabel,
                    style: theme.textTheme.bodyMedium?.copyWith(
                      color: theme.colorScheme.onSurfaceVariant,
                    ),
                  ),
                ],
              ),
            ),
          ],
        ),
        const Divider(height: 28),
        if (Platform.isWindows ||
            (Platform.isMacOS && kDirectDistribution)) ...[
          _DesktopUpdateTile(
            checking: update.isLoading,
            failed: update.hasError,
            result: update.value,
            onCheck: _checkForUpdates,
            onAction: _startUpdate,
            installing: manual.busy || _checkingLatest,
            progress: manual.busy ? manual.progress : null,
          ),
          const Divider(height: 28),
          AppInfoTile(
            icon: AppIcons.importFile,
            title: 'Update automatically',
            subtitle: 'Download new versions around 11 pm',
            trailing: Switch(
              value: ref.watch(autoUpdateEnabledProvider).value ?? true,
              onChanged: (value) => unawaited(
                ref.read(autoUpdateEnabledProvider.notifier).set(value),
              ),
            ),
          ),
          const Divider(height: 28),
        ],
        AppInfoTile(
          icon: AppIcons.externalLink,
          title: 'Privacy policy',
          subtitle: 'thinkswift.com/privacy',
          onTap: () => launchUrl(
            Uri.parse('https://thinkswift.com/privacy/'),
            mode: LaunchMode.externalApplication,
          ),
        ),
        const Divider(height: 28),
        const LiblinphoneAttributionTile(),
      ],
    );
  }
}

class _DesktopUpdateTile extends StatelessWidget {
  const _DesktopUpdateTile({
    required this.checking,
    required this.failed,
    required this.result,
    required this.onCheck,
    required this.onAction,
    required this.installing,
    required this.progress,
  });

  final bool checking;
  final bool failed;
  final DesktopUpdateResult? result;
  final VoidCallback onCheck;
  final Future<void> Function(DesktopRelease release) onAction;
  final bool installing;
  final double? progress;

  @override
  Widget build(BuildContext context) {
    final release = result?.release;
    final available = result?.status == DesktopUpdateStatus.available;
    final subtitle = switch (result?.status) {
      DesktopUpdateStatus.available =>
        'Version ${release!.version} is available',
      DesktopUpdateStatus.upToDate => 'You have the latest version',
      DesktopUpdateStatus.notConfigured => 'Update service is not configured',
      DesktopUpdateStatus.unsupported =>
        'Updates are unavailable on this device',
      null =>
        failed
            ? 'Unable to check for updates'
            : 'Check the secure VoipCloud release channel',
    };

    return AppInfoTile(
      icon: AppIcons.importFile,
      title: available ? 'Update available' : 'Desktop updates',
      subtitle: installing
          ? progress == null
                ? 'Preparing update…'
                : 'Downloading update… ${(progress! * 100).round()}%'
          : checking
          ? 'Checking for updates…'
          : subtitle,
      trailing: checking || installing
          ? const SizedBox.square(
              dimension: 20,
              child: CircularProgressIndicator(strokeWidth: 2),
            )
          : available
          ? Row(
              mainAxisSize: MainAxisSize.min,
              children: [
                IconButton(
                  tooltip: 'Check again',
                  icon: const Icon(Icons.refresh),
                  onPressed: onCheck,
                ),
                const SizedBox(width: 4),
                FilledButton(
                  onPressed: () => onAction(release!),
                  child: const Text('Update'),
                ),
              ],
            )
          : TextButton(onPressed: onCheck, child: const Text('Check')),
      onTap: checking || installing || available ? null : onCheck,
    );
  }
}
