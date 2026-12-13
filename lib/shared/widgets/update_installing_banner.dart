import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../core/updates/auto_update.dart';
import '../../features/settings/application/manual_update_controller.dart';

/// Shows a banner across the top while an update is downloading or while
/// VoipCloud is about to close to install one, on every screen.
class UpdateInstallingBanner extends ConsumerWidget {
  const UpdateInstallingBanner({required this.child, super.key});

  final Widget child;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final closing = ref.watch(updateInstallingNoticeProvider);
    final manual = ref.watch(manualUpdateProvider);
    if (!closing && !manual.busy) return child;
    final progress = manual.progress;
    return Column(
      children: [
        MaterialBanner(
          leading: const SizedBox.square(
            dimension: 20,
            child: CircularProgressIndicator(strokeWidth: 2),
          ),
          content: closing
              ? const Text(
                  'VoipCloud is installing an update and will restart in a moment.',
                )
              : Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    Text(
                      progress == null || progress >= 1
                          ? 'Preparing the update…'
                          : 'Downloading the update… ${(progress * 100).round()}%',
                    ),
                    const SizedBox(height: 6),
                    LinearProgressIndicator(
                      value: progress == null || progress >= 1
                          ? null
                          : progress,
                    ),
                  ],
                ),
          actions: const [SizedBox.shrink()],
        ),
        Expanded(child: child),
      ],
    );
  }
}
