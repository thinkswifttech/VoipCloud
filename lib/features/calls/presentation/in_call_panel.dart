import '../../accounts/presentation/line_widgets.dart';
import 'dart:async';
import 'dart:io' show Platform;

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:go_router/go_router.dart';

import '../../../app/router/route_names.dart';
import '../../../app/theme/app_theme.dart';
import '../../../shared/icons/app_icons.dart';
import '../../../voip/platform/proximity_screen_control.dart';
import '../../contacts/presentation/contacts_providers.dart';
import '../../directory/presentation/directory_providers.dart';
import '../../dialer/presentation/dialer_input_platform.dart';
import '../../session/presentation/session_controller.dart';
import '../../sip/application/sip_service.dart';
import '../domain/audio_output_route.dart';
import '../domain/call_quality_info.dart';
import '../domain/call_status.dart';
import '../domain/voip_call.dart';
import 'add_call_dialog.dart';
import 'audio_route_picker.dart';
import 'call_duration.dart';
import 'call_quality_sheet.dart';
import 'call_session_providers.dart';
import 'call_waiting_banner.dart';
import 'call_waiting_presentation.dart';
import 'caller_avatar.dart';
import 'caller_identity.dart';

/// In-call controls hosted by the Dial tab (and ActiveCallScreen fallback).
class InCallPanel extends ConsumerStatefulWidget {
  const InCallPanel({
    required this.call,
    this.enableProximity = true,
    super.key,
  });

  final VoipCall call;
  final bool enableProximity;

  @override
  ConsumerState<InCallPanel> createState() => _InCallPanelState();
}

class _InCallPanelState extends ConsumerState<InCallPanel> {
  static const _dtmfKeys = [
    ('1', ''),
    ('2', 'ABC'),
    ('3', 'DEF'),
    ('4', 'GHI'),
    ('5', 'JKL'),
    ('6', 'MNO'),
    ('7', 'PQRS'),
    ('8', 'TUV'),
    ('9', 'WXYZ'),
    ('*', ''),
    ('0', ''),
    ('#', ''),
  ];

  final _proximity = const ProximityScreenControl();
  final _dtmfKeyboardFocus = FocusNode(debugLabel: 'in-call-dtmf-keypad');
  bool _proximityEnabled = false;
  bool _showKeypad = false;
  bool _preparingTransfer = false;
  String _dtmfBuffer = '';
  CallQualityInfo? _quality;
  Timer? _qualityTimer;
  Timer? _durationTimer;

  @override
  void initState() {
    super.initState();
    if (_canReadQuality(widget.call.status)) {
      _refreshQuality();
    }
    _qualityTimer = Timer.periodic(const Duration(seconds: 3), (_) {
      _refreshQuality();
    });
    _durationTimer = Timer.periodic(const Duration(seconds: 1), (_) {
      if (!mounted) return;
      final active = ref.read(displayedInCallProvider);
      if (active != null && _canReadQuality(active.status)) {
        setState(() {});
      }
    });
  }

  @override
  void didUpdateWidget(covariant InCallPanel oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.call.id != widget.call.id) {
      _quality = null;
    }
    if (_canReadQuality(widget.call.status) &&
        (oldWidget.call.id != widget.call.id ||
            !_canReadQuality(oldWidget.call.status))) {
      _refreshQuality();
    }
  }

  @override
  void dispose() {
    _qualityTimer?.cancel();
    _durationTimer?.cancel();
    _dtmfKeyboardFocus.dispose();
    _setProximity(false);
    super.dispose();
  }

  Future<void> _refreshQuality() async {
    final active = ref.read(displayedInCallProvider);
    final call = isInCallUiCall(active) ? active! : widget.call;
    // Linphone's RTP/RTCP statistics are not valid before media streams exist.
    // Some iOS SDK builds access an uninitialised native stats object when
    // queried during IncomingReceived/OutgoingProgress, which can terminate
    // the process instead of returning an ordinary Swift error.
    if (!_canReadQuality(call.status)) {
      return;
    }
    try {
      final info = await ref
          .read(sipServiceProvider)
          .getCallQuality(callId: call.id);
      if (!mounted) return;
      setState(() => _quality = info);
    } catch (_) {
      // Keep the last known reading; quality is best-effort.
    }
  }

  bool _canReadQuality(CallStatus status) {
    return status == CallStatus.active || status == CallStatus.held;
  }

  @override
  Widget build(BuildContext context) {
    // Prefer the live session call so keypad ↔ controls share the same
    // mute / audio-route state without relying on a stale widget snapshot.
    final live = ref.watch(displayedInCallProvider);
    // Linphone may promote a temporary object ID to the SIP Call-ID after this
    // widget was created, so the live provider snapshot is always the
    // authoritative control target, including during multi-call workflows.
    final call = isInCallUiCall(live) ? live! : widget.call;
    final contacts = ref.watch(contactsProvider).value ?? const [];
    final directory = ref.watch(directoryProvider).value ?? const [];
    final calls = ref.watch(liveCallsProvider).value ?? const <VoipCall>[];
    final postDialPrompt = ref.watch(postDialPromptProvider).value;
    final attendedSession = ref.watch(attendedTransferSessionProvider);
    final activeConferenceCalls = calls
        .where((candidate) => candidate.status == CallStatus.active)
        .toList(growable: false);
    final conferenceActive = activeConferenceCalls.length > 1;
    VoipCall? heldCall;
    for (final candidate in calls) {
      if (candidate.id != call.id && candidate.status == CallStatus.held) {
        heldCall = candidate;
        break;
      }
    }
    final secondaryDirectory =
        ref.watch(secondaryDirectoryProvider).value ?? const [];
    final identity = resolveCallerIdentity(
      call: call,
      contacts: contacts,
      directory: directory,
      secondaryDirectory: secondaryDirectory,
    );
    final displayName = identity.label;
    final heldIdentity = heldCall == null
        ? null
        : resolveCallerIdentity(
            call: heldCall,
            contacts: contacts,
            directory: directory,
            secondaryDirectory: secondaryDirectory,
          );

    if (attendedSession != null) {
      final original = calls
          .where((candidate) => candidate.id == attendedSession.originalCallId)
          .firstOrNull;
      final consultationExists = calls.any(
        (candidate) => candidate.id != attendedSession.originalCallId,
      );
      // Ending/cancelling the consultation automatically restores the held
      // caller. Clear the UI workflow only after that restoration is visible;
      // do not clear it during the short gap before the outgoing leg appears.
      if (original == null ||
          (!consultationExists && original.status == CallStatus.active)) {
        WidgetsBinding.instance.addPostFrameCallback((_) {
          if (!mounted) return;
          final current = ref.read(attendedTransferSessionProvider);
          if (current == attendedSession) {
            ref.read(attendedTransferSessionProvider.notifier).clear();
          }
        });
      }
    }

    ref.listen(displayedInCallProvider, (_, liveCall) {
      if (!widget.enableProximity ||
          liveCall == null ||
          !isInCallUiCall(liveCall) ||
          _showKeypad) {
        _setProximity(false);
        return;
      }
      _setProximity(liveCall.audioRoute == AudioOutputRoute.earpiece);
    });

    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted) return;
      if (!widget.enableProximity || _showKeypad) {
        _setProximity(false);
        return;
      }
      _setProximity(call.audioRoute == AudioOutputRoute.earpiece);
    });

    final acceptsKeyboardInput = supportsDesktopDialerKeyboard();
    return Focus(
      focusNode: _dtmfKeyboardFocus,
      autofocus: acceptsKeyboardInput,
      onKeyEvent: acceptsKeyboardInput ? _handleDtmfKeyEvent : null,
      child: AnimatedSwitcher(
        duration: const Duration(milliseconds: 220),
        switchInCurve: Curves.easeOutCubic,
        switchOutCurve: Curves.easeInCubic,
        child: _showKeypad
            ? KeyedSubtree(
                key: const ValueKey('in-call-keypad'),
                child: _buildKeypad(context, call, displayName),
              )
            : KeyedSubtree(
                key: const ValueKey('in-call-controls'),
                child: _buildControls(
                  context,
                  call,
                  identity,
                  displayName,
                  desktopLayout: acceptsKeyboardInput,
                  calls: calls,
                  attendedSession: attendedSession,
                  conferenceActive: conferenceActive,
                  heldCall: heldCall,
                  heldIdentity: heldIdentity,
                  postDialPrompt: postDialPrompt,
                ),
              ),
      ),
    );
  }

  Widget _buildControls(
    BuildContext context,
    VoipCall call,
    CallerIdentity identity,
    String displayName, {
    required bool desktopLayout,
    required List<VoipCall> calls,
    required AttendedTransferSession? attendedSession,
    required bool conferenceActive,
    VoipCall? heldCall,
    CallerIdentity? heldIdentity,
    PostDialPrompt? postDialPrompt,
  }) {
    final theme = Theme.of(context);
    final quality = _quality;
    final qualityScore = quality?.currentQuality;
    final qualityColor = _qualityColor(qualityScore);
    // Quality is only readable once the call is answered; before that say what is happening.
    final qualityLabel =
        quality?.qualityLabel ??
        (call.status == CallStatus.active ? 'Checking…' : 'Calling…');
    final bars = _qualityBars(qualityScore);
    final durationLabel = _durationLabel(call);
    final waiting = selectWaitingCall(calls, excludingId: call.id);
    final waitingIdentity = waiting == null
        ? null
        : resolveCallerIdentity(
            call: waiting,
            contacts: ref.watch(contactsProvider).value ?? const [],
            directory: ref.watch(directoryProvider).value ?? const [],
            secondaryDirectory:
                ref.watch(secondaryDirectoryProvider).value ?? const [],
          );

    return LayoutBuilder(
      builder: (context, constraints) {
        final short = constraints.maxHeight < 650;
        final veryShort = constraints.maxHeight < 500;
        final narrow = constraints.maxWidth < 380;
        final dense = short || narrow;
        // A typical phone is narrower than 380 logical pixels, but that alone
        // should not force call controls down to desktop-compact sizing. Keep
        // the larger, touch-first controls unless vertical space is genuinely
        // constrained.
        final compactActions = desktopLayout ? dense : veryShort;
        final prominentMobileActions = !desktopLayout && !veryShort;
        final actionGap = dense ? 8.0 : 14.0;
        final transferAvailable =
            ref.watch(sessionControllerProvider).value?.directoryAccess != null;
        final consultationCall = attendedSession == null
            ? null
            : calls
                  .where((item) => item.id != attendedSession.originalCallId)
                  .firstOrNull;
        final attendedTransferActive =
            attendedSession != null &&
            heldCall?.id == attendedSession.originalCallId &&
            consultationCall != null;
        final consultationConnected = call.status == CallStatus.active;
        final transferSession = resolveConsultationTransferSession(
          displayedCall: call,
          heldCall: heldCall,
          destinationLabel: displayName,
          session: attendedSession,
        );

        final actions = <Widget>[
          _CallAction(
            icon: call.isMuted ? AppIcons.muteOff : AppIcons.muteOn,
            label: 'Mute',
            selected: call.isMuted,
            compact: compactActions,
            prominent: prominentMobileActions,
            onPressed: () => unawaited(_setMuted(call)),
          ),
          _AudioRouteAction(
            route: call.audioRoute,
            compact: compactActions,
            prominent: prominentMobileActions,
            onPressed: () => showAudioRoutePicker(
              context: context,
              ref: ref,
              selectedRoute: call.audioRoute,
            ),
          ),
          if (!conferenceActive)
            _CallAction(
              icon: AppIcons.hold,
              label: 'Hold',
              selected: call.status == CallStatus.held,
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: () => unawaited(_toggleHold(context, call)),
            ),
          _CallAction(
            icon: AppIcons.navDialer,
            label: 'Dialpad',
            compact: compactActions,
            prominent: prominentMobileActions,
            onPressed: () => setState(() {
              _showKeypad = true;
              _setProximity(false);
            }),
          ),
          if (attendedSession == null &&
              transferSession == null &&
              heldCall == null &&
              calls.length <= 1 &&
              (call.status == CallStatus.active ||
                  call.status == CallStatus.held) &&
              !conferenceActive)
            _CallAction(
              icon: AppIcons.add,
              label: 'Add call',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: () => unawaited(showAddCallDialog(context, ref)),
            ),
          if (transferAvailable &&
              attendedSession == null &&
              heldCall == null &&
              call.status == CallStatus.active &&
              !conferenceActive)
            _CallAction(
              icon: AppIcons.callForward,
              label: 'Blind transfer',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: () {
                ref
                    .read(callTransferModeProvider.notifier)
                    .begin(
                      kind: CallTransferKind.blind,
                      originalCallId: call.id,
                    );
                context.go(RoutePaths.directory);
              },
            ),
          if (transferAvailable &&
              attendedSession == null &&
              heldCall == null &&
              call.status == CallStatus.active &&
              !conferenceActive)
            _CallAction(
              icon: AppIcons.attendedTransfer,
              label: 'Attended',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: _preparingTransfer
                  ? null
                  : () => unawaited(_prepareAttendedTransfer(context, call)),
            ),
          if (transferSession != null && !conferenceActive)
            _CallAction(
              icon: AppIcons.callForward,
              label: 'Transfer',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: consultationConnected
                  ? () => unawaited(
                      _completeAttendedTransfer(context, transferSession, call),
                    )
                  : null,
            ),
          if (attendedTransferActive)
            _CallAction(
              icon: AppIcons.close,
              label: 'Cancel transfer',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: () => unawaited(
                _cancelAttendedTransfer(
                  context,
                  attendedSession,
                  consultationCall,
                ),
              ),
            ),
          if (heldCall != null &&
              call.status == CallStatus.active &&
              !conferenceActive)
            _CallAction(
              icon: AppIcons.mergeCalls,
              label: 'Merge',
              compact: compactActions,
              prominent: prominentMobileActions,
              onPressed: () => unawaited(_mergeCalls(context, call, heldCall)),
            ),
        ];

        return Column(
          children: [
            Expanded(
              child: CustomScrollView(
                slivers: [
                  SliverFillRemaining(
                    hasScrollBody: false,
                    child: Padding(
                      padding: EdgeInsets.only(
                        top: dense ? 4 : 8,
                        bottom: dense ? 8 : 16,
                      ),
                      child: Column(
                        children: [
                          if (waiting != null) ...[
                            CallWaitingBanner(
                              callerName: waitingIdentity!.label,
                              onView: () {
                                final current = selectWaitingCall(
                                  ref.read(liveCallsProvider).value ?? const [],
                                  excludingId: call.id,
                                );
                                if (current == null) return;
                                ref
                                    .read(
                                      callWaitingPresentationProvider.notifier,
                                    )
                                    .showWaiting(current.id);
                                context.go(
                                  RoutePaths.incomingCallPath(current.id),
                                );
                              },
                            ),
                            const SizedBox(height: 12),
                          ],
                          _CallQualityHeader(
                            bars: bars,
                            color: qualityColor,
                            label: qualityLabel,
                            onDetails: () => showCallQualitySheet(
                              context: context,
                              ref: ref,
                              callId: call.id,
                            ),
                          ),
                          SizedBox(height: veryShort ? 6 : (short ? 12 : 28)),
                          CallerAvatar(
                            identity: identity,
                            radius: veryShort ? 34 : (short ? 42 : 56),
                          ),
                          SizedBox(height: veryShort ? 8 : (short ? 12 : 20)),
                          Text(
                            displayName,
                            maxLines: 2,
                            overflow: TextOverflow.ellipsis,
                            textAlign: TextAlign.center,
                            style:
                                (dense
                                        ? theme.textTheme.headlineSmall
                                        : theme.textTheme.headlineMedium)
                                    ?.copyWith(
                                      fontFamily: AppTheme.bodyFontFamily,
                                      fontWeight: FontWeight.w700,
                                      letterSpacing: 0,
                                    ),
                          ),
                          if ((identity.isResolvedName &&
                                  identity.number.isNotEmpty &&
                                  identity.number != displayName) ||
                              durationLabel != null) ...[
                            const SizedBox(height: 4),
                            Text(
                              [
                                if (identity.isResolvedName &&
                                    identity.number.isNotEmpty &&
                                    identity.number != displayName)
                                  identity.number,
                                ?durationLabel,
                              ].join(' · '),
                              textAlign: TextAlign.center,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: AppTheme.numberStyle(
                                theme.textTheme.titleMedium?.copyWith(
                                  color: theme.colorScheme.onSurfaceVariant,
                                ),
                              ),
                            ),
                          ],
                          if (call.line != null) ...[
                            const SizedBox(height: 6),
                            CallLineBadge(line: call.line, prefix: 'On'),
                          ],
                          const SizedBox(height: 6),
                          Text(
                            conferenceActive
                                ? 'Conference · ${calls.where((candidate) => candidate.status == CallStatus.active).length} participants'
                                : _statusLabel(call.status),
                            style: theme.textTheme.labelLarge?.copyWith(
                              color: theme.colorScheme.primary,
                              fontWeight: FontWeight.w600,
                              letterSpacing: 0,
                            ),
                          ),
                          if (postDialPrompt?.callId == call.id)
                            Padding(
                              padding: EdgeInsets.only(top: dense ? 8 : 12),
                              child: _PostDialPromptCard(
                                digits: postDialPrompt!.digits,
                                onSend: () => unawaited(
                                  ref
                                      .read(sipServiceProvider)
                                      .continuePostDial(call.id),
                                ),
                                onCancel: () => ref
                                    .read(sipServiceProvider)
                                    .cancelPostDial(call.id),
                              ),
                            ),
                          AnimatedSwitcher(
                            duration: const Duration(milliseconds: 220),
                            switchInCurve: Curves.easeOutCubic,
                            switchOutCurve: Curves.easeInCubic,
                            child: heldCall == null || heldIdentity == null
                                ? const SizedBox(key: ValueKey('no-held-call'))
                                : Padding(
                                    key: ValueKey('held-${heldCall.id}'),
                                    padding: EdgeInsets.only(
                                      top: dense ? 10 : 16,
                                    ),
                                    child: _HeldCallCard(
                                      identity: heldIdentity,
                                      compact: dense,
                                      workflowLabel: attendedTransferActive
                                          ? 'Original caller on hold'
                                          : 'On hold',
                                      onSwap: attendedTransferActive
                                          ? null
                                          : () => unawaited(
                                              _swapToCall(heldCall.id),
                                            ),
                                    ),
                                  ),
                          ),
                          SizedBox(height: veryShort ? 10 : (short ? 16 : 30)),
                          if (desktopLayout)
                            Wrap(
                              alignment: WrapAlignment.center,
                              runAlignment: WrapAlignment.center,
                              spacing: actionGap,
                              runSpacing: dense ? 10 : 18,
                              children: actions,
                            )
                          else
                            _MobileCallActions(
                              actions: actions,
                              compact: compactActions,
                            ),
                          if (!short) const Spacer(),
                        ],
                      ),
                    ),
                  ),
                ],
              ),
            ),
            DecoratedBox(
              decoration: BoxDecoration(
                color: theme.colorScheme.surface,
                border: Border(
                  top: BorderSide(
                    color: theme.colorScheme.outlineVariant.withValues(
                      alpha: 0.65,
                    ),
                  ),
                ),
              ),
              child: SafeArea(
                top: false,
                minimum: EdgeInsets.symmetric(vertical: dense ? 6 : 10),
                child: Center(
                  child: _EndCallButton(
                    compact: dense,
                    onPressed: () => unawaited(_endCall(call)),
                  ),
                ),
              ),
            ),
          ],
        );
      },
    );
  }

  Future<void> _toggleHold(BuildContext context, VoipCall call) async {
    final service = ref.read(sipServiceProvider);
    final messenger = ScaffoldMessenger.of(context);
    final resuming = call.status == CallStatus.held;
    try {
      if (resuming) {
        await service.resume(call.id);
      } else {
        await service.hold(call.id);
      }
    } catch (_) {
      messenger.showSnackBar(
        SnackBar(
          content: Text(
            resuming
                ? "Couldn't resume the call. Please try again."
                : "Couldn't put the call on hold. Please try again.",
          ),
        ),
      );
      await service.syncCurrentCall();
    }
  }

  Widget _buildKeypad(BuildContext context, VoipCall call, String displayName) {
    final theme = Theme.of(context);
    final digits = _dtmfBuffer.isEmpty ? displayName : _dtmfBuffer;
    return Column(
      children: [
        const SizedBox(height: 36),
        Text(
          digits,
          maxLines: 1,
          overflow: TextOverflow.ellipsis,
          textAlign: TextAlign.center,
          style: AppTheme.numberStyle(
            theme.textTheme.headlineSmall,
            fontWeight: FontWeight.w700,
          ),
        ),
        const SizedBox(height: 28),
        Expanded(
          child: LayoutBuilder(
            builder: (context, constraints) {
              final maxWidth = constraints.maxWidth.clamp(0.0, 340.0);
              final height = constraints.maxHeight;
              // Keep keys circular-ish and fully visible on short screens.
              final cell = (maxWidth / 3).clamp(56.0, 92.0);
              final spacing = height < 340 ? 8.0 : 12.0;
              final gridHeight = cell * 4 + spacing * 3;
              final scale = gridHeight > height && height > 0
                  ? height / gridHeight
                  : 1.0;
              final keySize = (cell * scale).clamp(48.0, 92.0);
              final gap = (spacing * scale).clamp(6.0, 12.0);

              return Center(
                child: SizedBox(
                  width: keySize * 3 + gap * 2,
                  child: GridView.builder(
                    shrinkWrap: true,
                    physics: const NeverScrollableScrollPhysics(),
                    itemCount: _dtmfKeys.length,
                    gridDelegate: SliverGridDelegateWithFixedCrossAxisCount(
                      crossAxisCount: 3,
                      mainAxisSpacing: gap,
                      crossAxisSpacing: gap,
                      mainAxisExtent: keySize,
                    ),
                    itemBuilder: (context, index) {
                      final (value, letters) = _dtmfKeys[index];
                      return _DtmfKey(
                        value: value,
                        letters: letters,
                        compact: keySize < 70,
                        onPressed: () => _sendDtmf(value),
                      );
                    },
                  ),
                ),
              );
            },
          ),
        ),
        const SizedBox(height: 8),
        // Phone.app-style footer: Hide left, End centered, Audio right.
        SizedBox(
          height: 96,
          child: Stack(
            alignment: Alignment.center,
            children: [
              Align(
                alignment: Alignment.centerLeft,
                child: Padding(
                  padding: const EdgeInsets.only(left: 12),
                  child: _CallAction(
                    icon: AppIcons.keypad,
                    label: 'Hide',
                    onPressed: () => setState(() => _showKeypad = false),
                  ),
                ),
              ),
              _EndCallButton(onPressed: () => unawaited(_endCall(call))),
              Align(
                alignment: Alignment.centerRight,
                child: Padding(
                  padding: const EdgeInsets.only(right: 12),
                  child: _AudioRouteAction(
                    route: call.audioRoute,
                    onPressed: () => showAudioRoutePicker(
                      context: context,
                      ref: ref,
                      selectedRoute: call.audioRoute,
                    ),
                  ),
                ),
              ),
            ],
          ),
        ),
        const SizedBox(height: 12),
      ],
    );
  }

  KeyEventResult _handleDtmfKeyEvent(FocusNode node, KeyEvent event) {
    if (event is! KeyDownEvent) return KeyEventResult.ignored;

    final keyboard = HardwareKeyboard.instance;
    if (keyboard.isControlPressed ||
        keyboard.isMetaPressed ||
        keyboard.isAltPressed) {
      return KeyEventResult.ignored;
    }

    if (event.logicalKey == LogicalKeyboardKey.escape) {
      setState(() => _showKeypad = false);
      return KeyEventResult.handled;
    }

    final value = dtmfCharacterFromKeyboard(event.character);
    if (value == null) return KeyEventResult.ignored;
    if (!_showKeypad) {
      setState(() => _showKeypad = true);
      _setProximity(false);
    }
    _sendDtmf(value);
    return KeyEventResult.handled;
  }

  void _sendDtmf(String value) {
    setState(() => _dtmfBuffer = '$_dtmfBuffer$value');
    ref.read(sipServiceProvider).sendDtmf(value);
  }

  Future<void> _setMuted(VoipCall call) async {
    try {
      await ref.read(sipServiceProvider).mute(!call.isMuted);
    } catch (_) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text("Couldn't change mute. Please try again."),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  Future<void> _endCall(VoipCall call) async {
    final liveCalls = ref.read(liveCallsProvider).value ?? const <VoipCall>[];
    final conferenceCalls = liveCalls
        .where((candidate) => candidate.status == CallStatus.active)
        .toList(growable: false);
    try {
      final service = ref.read(sipServiceProvider);
      if (conferenceCalls.length > 1) {
        for (final participant in conferenceCalls) {
          await service.endCall(participant.id);
        }
      } else {
        await service.endCall(call.id);
      }
    } catch (_) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text("Couldn't end the call. Please try again."),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  Future<void> _swapToCall(String callId) async {
    try {
      await ref.read(sipServiceProvider).switchToCall(callId);
    } catch (_) {
      if (!mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text("Couldn't switch calls. Please try again."),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  Future<void> _prepareAttendedTransfer(
    BuildContext context,
    VoipCall call,
  ) async {
    if (_preparingTransfer) return;
    setState(() => _preparingTransfer = true);
    final service = ref.read(sipServiceProvider);
    try {
      await service.prepareAttendedTransfer(call.id);
      if (!mounted || !context.mounted) {
        if (service.liveCalls.length == 1 &&
            service.liveCalls.single.id == call.id &&
            service.liveCalls.single.status == CallStatus.held) {
          await service.resume(call.id);
        }
        return;
      }
      ref
          .read(callTransferModeProvider.notifier)
          .begin(kind: CallTransferKind.attended, originalCallId: call.id);
      context.go(RoutePaths.directory);
    } catch (_) {
      if (!mounted || !context.mounted) return;
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text("Couldn't put the caller on hold. Please try again."),
        ),
      );
    } finally {
      if (mounted) setState(() => _preparingTransfer = false);
    }
  }

  Future<void> _completeAttendedTransfer(
    BuildContext context,
    AttendedTransferSession session,
    VoipCall consultationCall,
  ) async {
    final messenger = ScaffoldMessenger.of(context);
    try {
      await ref
          .read(sipServiceProvider)
          .completeAttendedTransfer(
            originalCallId: session.originalCallId,
            consultationCallId: consultationCall.id,
          );
      ref.read(attendedTransferSessionProvider.notifier).clear();
      messenger.showSnackBar(
        SnackBar(content: Text('Transferring to ${session.destinationLabel}…')),
      );
    } catch (error) {
      messenger.showSnackBar(
        const SnackBar(
          content: Text('Unable to complete the attended transfer.'),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  Future<void> _cancelAttendedTransfer(
    BuildContext context,
    AttendedTransferSession session,
    VoipCall consultationCall,
  ) async {
    final messenger = ScaffoldMessenger.of(context);
    try {
      await ref
          .read(sipServiceProvider)
          .cancelAttendedTransfer(
            originalCallId: session.originalCallId,
            consultationCallId: consultationCall.id,
          );
      ref.read(attendedTransferSessionProvider.notifier).clear();
    } catch (_) {
      messenger.showSnackBar(
        const SnackBar(
          content: Text('Unable to cancel the attended transfer.'),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  Future<void> _mergeCalls(
    BuildContext context,
    VoipCall activeCall,
    VoipCall heldCall,
  ) async {
    final messenger = ScaffoldMessenger.of(context);
    try {
      await ref
          .read(sipServiceProvider)
          .mergeCalls(activeCallId: activeCall.id, heldCallId: heldCall.id);
      ref.read(attendedTransferSessionProvider.notifier).clear();
      messenger.showSnackBar(
        const SnackBar(content: Text('Calls merged into a conference.')),
      );
    } catch (_) {
      messenger.showSnackBar(
        const SnackBar(
          content: Text("Couldn't merge the calls. Please try again."),
        ),
      );
      await ref.read(sipServiceProvider).syncCurrentCall();
    }
  }

  void _setProximity(bool enabled) {
    if (_proximityEnabled == enabled) {
      return;
    }
    _proximityEnabled = enabled;
    unawaited(_proximity.setEnabled(enabled));
  }

  String _statusLabel(CallStatus status) {
    return switch (status) {
      CallStatus.ringing => 'Ringing',
      CallStatus.dialing => 'Calling',
      CallStatus.connecting => 'Connecting',
      CallStatus.active => 'Connected',
      CallStatus.held => 'On hold',
      CallStatus.ended => 'Ended',
      CallStatus.missed => 'Missed',
      CallStatus.failed => 'Failed',
    };
  }

  String? _durationLabel(VoipCall call) {
    if (!_canReadQuality(call.status)) return null;
    final quality = _quality;
    final matchesCall = quality != null && quality.callId == call.id;
    final seconds = estimatedCallDurationSeconds(
      sampledSeconds: matchesCall ? quality.durationSeconds : null,
      sampledAt: matchesCall ? quality.capturedAt : null,
      now: DateTime.now(),
    );
    return formatCallDuration(seconds);
  }
}

class _PostDialPromptCard extends StatelessWidget {
  const _PostDialPromptCard({
    required this.digits,
    required this.onSend,
    required this.onCancel,
  });

  final String digits;
  final VoidCallback onSend;
  final VoidCallback onCancel;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return ConstrainedBox(
      constraints: const BoxConstraints(maxWidth: 420),
      child: Material(
        color: theme.colorScheme.surfaceContainerHighest,
        borderRadius: BorderRadius.circular(16),
        child: Padding(
          padding: const EdgeInsets.fromLTRB(16, 10, 8, 10),
          child: Row(
            children: [
              const Icon(Icons.pause_circle_outline_rounded),
              const SizedBox(width: 10),
              Expanded(
                child: Text(
                  digits.isEmpty
                      ? 'Continue post-dial sequence?'
                      : 'Send $digits?',
                  maxLines: 2,
                  overflow: TextOverflow.ellipsis,
                ),
              ),
              TextButton(onPressed: onCancel, child: const Text('Cancel')),
              FilledButton(onPressed: onSend, child: const Text('Send')),
            ],
          ),
        ),
      ),
    );
  }
}

class _HeldCallCard extends StatelessWidget {
  const _HeldCallCard({
    required this.identity,
    required this.onSwap,
    required this.compact,
    this.workflowLabel = 'On hold',
  });

  final CallerIdentity identity;
  final VoidCallback? onSwap;
  final bool compact;
  final String workflowLabel;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return ConstrainedBox(
      constraints: const BoxConstraints(maxWidth: 420),
      child: Material(
        color: theme.colorScheme.surfaceContainerHighest,
        borderRadius: BorderRadius.circular(16),
        child: InkWell(
          borderRadius: BorderRadius.circular(16),
          onTap: onSwap,
          child: Padding(
            padding: EdgeInsets.symmetric(
              horizontal: compact ? 12 : 16,
              vertical: compact ? 9 : 12,
            ),
            child: Row(
              children: [
                Container(
                  width: compact ? 36 : 42,
                  height: compact ? 36 : 42,
                  decoration: BoxDecoration(
                    color: theme.colorScheme.primaryContainer,
                    shape: BoxShape.circle,
                  ),
                  alignment: Alignment.center,
                  child: Icon(
                    AppIcons.hold,
                    size: compact ? 18 : 20,
                    color: theme.colorScheme.onPrimaryContainer,
                  ),
                ),
                SizedBox(width: compact ? 10 : 12),
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    mainAxisSize: MainAxisSize.min,
                    children: [
                      Text(workflowLabel, style: theme.textTheme.labelMedium),
                      Text(
                        identity.label,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: theme.textTheme.titleSmall?.copyWith(
                          fontWeight: FontWeight.w700,
                        ),
                      ),
                      if (identity.isResolvedName &&
                          identity.number.isNotEmpty &&
                          identity.number != identity.label)
                        Text(
                          identity.number,
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: theme.textTheme.bodySmall?.copyWith(
                            color: theme.colorScheme.onSurfaceVariant,
                          ),
                        ),
                    ],
                  ),
                ),
                if (onSwap != null) ...[
                  SizedBox(width: compact ? 6 : 12),
                  Semantics(
                    button: true,
                    label: 'Swap to ${identity.label}',
                    child: DecoratedBox(
                      decoration: BoxDecoration(
                        color: theme.colorScheme.primaryContainer,
                        borderRadius: BorderRadius.circular(999),
                      ),
                      child: Padding(
                        padding: EdgeInsets.symmetric(
                          horizontal: compact ? 10 : 12,
                          vertical: 9,
                        ),
                        child: Row(
                          mainAxisSize: MainAxisSize.min,
                          children: [
                            Icon(
                              AppIcons.swapCalls,
                              size: 20,
                              color: theme.colorScheme.onPrimaryContainer,
                            ),
                            if (!compact) ...[
                              const SizedBox(width: 6),
                              Text(
                                'Swap',
                                style: theme.textTheme.labelLarge?.copyWith(
                                  color: theme.colorScheme.onPrimaryContainer,
                                  fontWeight: FontWeight.w700,
                                ),
                              ),
                            ],
                          ],
                        ),
                      ),
                    ),
                  ),
                ],
              ],
            ),
          ),
        ),
      ),
    );
  }
}

/// Preserves the established phone control layout: three primary actions on
/// the first row and the remaining actions centered below. Desktop keeps the
/// adaptive wrap used for resizable windows and concurrent-call cards.
/// Splits call buttons into rows of at most three, spread evenly (7 buttons:
/// 3, 2, 2), so a narrow phone never pushes a button off the screen.
@visibleForTesting
List<List<T>> balancedActionRows<T>(List<T> actions) {
  final rowCount = (actions.length / 3).ceil();
  final rows = <List<T>>[];
  var start = 0;
  for (var index = 0; index < rowCount; index++) {
    final size =
        actions.length ~/ rowCount +
        (index < actions.length % rowCount ? 1 : 0);
    rows.add(actions.sublist(start, start + size));
    start += size;
  }
  return rows;
}

class _MobileCallActions extends StatelessWidget {
  const _MobileCallActions({required this.actions, required this.compact});

  final List<Widget> actions;
  final bool compact;

  @override
  Widget build(BuildContext context) {
    final spacing = compact ? 8.0 : 14.0;
    final rows = balancedActionRows(actions);

    Widget row(List<Widget> children) => Row(
      mainAxisSize: MainAxisSize.min,
      mainAxisAlignment: MainAxisAlignment.center,
      children: [
        for (var index = 0; index < children.length; index++) ...[
          if (index > 0) SizedBox(width: spacing),
          children[index],
        ],
      ],
    );

    return Column(
      mainAxisSize: MainAxisSize.min,
      children: [
        for (var index = 0; index < rows.length; index++) ...[
          if (index > 0) SizedBox(height: compact ? 10 : 18),
          row(rows[index]),
        ],
      ],
    );
  }
}

class _CallQualityHeader extends StatelessWidget {
  const _CallQualityHeader({
    required this.bars,
    required this.color,
    required this.label,
    required this.onDetails,
  });

  final int bars;
  final Color color;
  final String label;
  final VoidCallback onDetails;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return Row(
      children: [
        _SignalBars(
          activeBars: bars,
          color: color,
          inactiveColor: theme.colorScheme.onSurfaceVariant.withValues(
            alpha: 0.28,
          ),
        ),
        const SizedBox(width: 8),
        Expanded(
          child: Text(
            label,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: theme.textTheme.labelMedium?.copyWith(
              color: color,
              fontWeight: FontWeight.w700,
              letterSpacing: 0,
            ),
          ),
        ),
        IconButton(
          tooltip: 'Call quality details',
          onPressed: onDetails,
          icon: const Icon(AppIcons.info),
        ),
      ],
    );
  }
}

Color _qualityColor(double? score) {
  if (score == null || score < 0) {
    return const Color(0xFF9CA3AF);
  }
  if (score >= 4) return const Color(0xFF16A34A);
  if (score >= 3) return const Color(0xFFF59E0B);
  return const Color(0xFFDC2626);
}

/// Maps MOS (1–5) to 0–4 cellular-style bars.
int _qualityBars(double? score) {
  if (score == null || score < 0) return 0;
  if (score >= 4) return 4;
  if (score >= 3) return 3;
  if (score >= 2) return 2;
  if (score >= 1) return 1;
  return 0;
}

class _SignalBars extends StatelessWidget {
  const _SignalBars({
    required this.activeBars,
    required this.color,
    required this.inactiveColor,
  });

  final int activeBars;
  final Color color;
  final Color inactiveColor;

  static const _heights = [6.0, 10.0, 14.0, 18.0];

  @override
  Widget build(BuildContext context) {
    return SizedBox(
      width: 22,
      height: 18,
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.end,
        children: [
          for (var i = 0; i < 4; i++) ...[
            if (i > 0) const SizedBox(width: 2),
            Expanded(
              child: AnimatedContainer(
                duration: const Duration(milliseconds: 220),
                curve: Curves.easeOutCubic,
                height: _heights[i],
                decoration: BoxDecoration(
                  color: i < activeBars ? color : inactiveColor,
                  borderRadius: BorderRadius.circular(1.5),
                ),
              ),
            ),
          ],
        ],
      ),
    );
  }
}

class _EndCallButton extends StatelessWidget {
  const _EndCallButton({required this.onPressed, this.compact = false});

  static const _endCallRed = Color(0xFFDC2626);

  final VoidCallback onPressed;
  final bool compact;

  @override
  Widget build(BuildContext context) {
    return FilledButton(
      onPressed: onPressed,
      style: FilledButton.styleFrom(
        backgroundColor: _endCallRed,
        foregroundColor: Colors.white,
        disabledBackgroundColor: _endCallRed.withValues(alpha: 0.45),
        disabledForegroundColor: Colors.white,
        minimumSize: Size.square(compact ? 60 : 72),
        shape: const CircleBorder(),
      ),
      child: const Icon(AppIcons.callEnd, size: 28),
    );
  }
}

class _DtmfKey extends StatelessWidget {
  const _DtmfKey({
    required this.value,
    required this.letters,
    this.onPressed,
    this.compact = false,
  });

  final String value;
  final String letters;
  final VoidCallback? onPressed;
  final bool compact;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return Material(
      color: AppTheme.sheetControlBackground(theme.brightness),
      shape: const CircleBorder(),
      clipBehavior: Clip.antiAlias,
      child: InkWell(
        customBorder: const CircleBorder(),
        onTap: onPressed,
        child: Center(
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              Text(
                value,
                style: AppTheme.numberStyle(
                  compact
                      ? theme.textTheme.headlineSmall
                      : theme.textTheme.headlineMedium,
                  fontWeight: FontWeight.w700,
                ),
              ),
              if (letters.isNotEmpty)
                Text(
                  letters,
                  style: theme.textTheme.labelSmall?.copyWith(
                    color: theme.colorScheme.onSurfaceVariant,
                    fontWeight: FontWeight.w700,
                    fontSize: compact ? 9 : 11,
                    letterSpacing: 0.6,
                    height: 1,
                  ),
                ),
            ],
          ),
        ),
      ),
    );
  }
}

class _CallAction extends StatelessWidget {
  const _CallAction({
    required this.icon,
    required this.label,
    this.selected = false,
    this.compact = false,
    this.prominent = false,
    this.onPressed,
  });

  final IconData icon;
  final String label;
  final bool selected;
  final bool compact;
  final bool prominent;
  final VoidCallback? onPressed;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);

    final buttonSize = compact ? 54.0 : (prominent ? 76.0 : 64.0);
    final itemWidth = compact ? 66.0 : (prominent ? 88.0 : 76.0);
    return SizedBox(
      width: itemWidth,
      child: Column(
        children: [
          IconButton(
            tooltip: label,
            onPressed: onPressed,
            icon: Icon(icon, size: prominent ? 30 : null),
            style: IconButton.styleFrom(
              fixedSize: Size.square(buttonSize),
              backgroundColor: selected
                  ? theme.colorScheme.primary
                  : AppTheme.sheetControlBackground(theme.brightness),
              foregroundColor: selected
                  ? theme.colorScheme.onPrimary
                  : theme.colorScheme.onSurfaceVariant,
              disabledBackgroundColor: AppTheme.sheetControlBackground(
                theme.brightness,
              ).withValues(alpha: 0.55),
              disabledForegroundColor: theme.colorScheme.onSurfaceVariant
                  .withValues(alpha: 0.45),
            ),
          ),
          SizedBox(height: compact ? 5 : 8),
          Text(
            label,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style:
                (prominent
                        ? theme.textTheme.bodyMedium
                        : theme.textTheme.labelMedium)
                    ?.copyWith(
                      color: onPressed == null
                          ? theme.colorScheme.onSurfaceVariant.withValues(
                              alpha: 0.45,
                            )
                          : theme.colorScheme.onSurfaceVariant,
                      letterSpacing: 0,
                    ),
            textAlign: TextAlign.center,
          ),
        ],
      ),
    );
  }
}

/// Opens the shared audio sheet on every platform. The iOS system route picker
/// lives inside that sheet alongside the call-volume controls.
class _AudioRouteAction extends StatelessWidget {
  const _AudioRouteAction({
    required this.route,
    required this.onPressed,
    this.compact = false,
    this.prominent = false,
  });

  final AudioOutputRoute route;
  final VoidCallback onPressed;
  final bool compact;
  final bool prominent;

  @override
  Widget build(BuildContext context) {
    final action = _CallAction(
      icon: _audioRouteIcon(route),
      label: 'Audio',
      selected: route != AudioOutputRoute.earpiece,
      compact: compact,
      prominent: prominent,
      onPressed: onPressed,
    );
    if (!Platform.isIOS) return action;
    // Apple's public picker is the direct tap target, not a second sheet.
    return Stack(
      children: [
        IgnorePointer(child: action),
        const Positioned.fill(
          child: UiKitView(viewType: 'voipcloud/audio_route_picker'),
        ),
      ],
    );
  }
}

IconData _audioRouteIcon(AudioOutputRoute route) {
  return switch (route) {
    AudioOutputRoute.earpiece => AppIcons.call,
    AudioOutputRoute.speaker => AppIcons.speakerOn,
    AudioOutputRoute.bluetooth => AppIcons.bluetooth,
    AudioOutputRoute.wired => Icons.headphones_rounded,
    AudioOutputRoute.streaming => Icons.devices_rounded,
  };
}
