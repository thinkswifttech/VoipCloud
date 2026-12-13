import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:phone_app/core/updates/auto_update.dart';
import 'package:phone_app/shared/widgets/update_installing_banner.dart';

void main() {
  testWidgets('banner appears only while an update is about to install', (
    tester,
  ) async {
    final container = ProviderContainer();
    addTearDown(container.dispose);
    await tester.pumpWidget(
      UncontrolledProviderScope(
        container: container,
        child: const MaterialApp(
          home: UpdateInstallingBanner(child: Text('app')),
        ),
      ),
    );
    expect(find.textContaining('installing an update'), findsNothing);

    container.read(updateInstallingNoticeProvider.notifier).set(true);
    await tester.pump();
    expect(find.textContaining('installing an update'), findsOneWidget);
    expect(find.text('app'), findsOneWidget);

    container.read(updateInstallingNoticeProvider.notifier).set(false);
    await tester.pump();
    expect(find.textContaining('installing an update'), findsNothing);
  });
}
