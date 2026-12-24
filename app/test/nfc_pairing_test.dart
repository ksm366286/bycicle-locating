import 'dart:async';

import 'package:bkl_app/app.dart';
import 'package:bkl_app/core/api/api_client.dart';
import 'package:bkl_app/core/map_access.dart';
import 'package:bkl_app/core/nfc/nfc_reader.dart';
import 'package:bkl_app/core/providers.dart';
import 'package:bkl_app/core/session.dart';
import 'package:flutter/cupertino.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

class _SignedInSession extends SessionController {
  @override
  Future<String?> build() async => 'test-token';
}

class _FakeNfcReader implements NfcReader {
  _FakeNfcReader({this.initialTag, this.scanResult, this.scanError});

  final BindTag? initialTag;
  final BindTag? scanResult;
  final NfcException? scanError;
  final StreamController<BindTag> _controller =
      StreamController<BindTag>.broadcast();

  bool _initialConsumed = false;
  int scanCalls = 0;
  int cancelCalls = 0;

  void emitIncoming(BindTag tag) => _controller.add(tag);

  @override
  Stream<BindTag> get incomingTags => _controller.stream;

  @override
  Future<BindTag?> takeInitialTag() async {
    if (_initialConsumed) return null;
    _initialConsumed = true;
    return initialTag;
  }

  @override
  Future<BindTag?> readBindTag() async {
    scanCalls++;
    if (scanError != null) throw scanError!;
    return scanResult;
  }

  @override
  Future<void> cancelRead() async {
    cancelCalls++;
  }

  @override
  void dispose() {
    unawaited(_controller.close());
  }
}

class _RecordingBindApi extends ApiClient {
  String? lastDeviceId;
  String? lastClaimCode;

  @override
  Future<DeviceView> bindDevice({
    required String deviceId,
    required String claimCode,
    String? label,
  }) async {
    lastDeviceId = deviceId;
    lastClaimCode = claimCode;
    return DeviceView(
      id: deviceId,
      model: 'BKL1',
      state: 'CLAIMED',
      bound: true,
      label: label,
    );
  }
}

Future<void> _pumpSignedInApp(
  WidgetTester tester, {
  required NfcReader nfcReader,
  ApiClient? apiClient,
}) async {
  tester.view.physicalSize = const Size(1080, 2400);
  tester.view.devicePixelRatio = 1.0;
  addTearDown(tester.view.resetPhysicalSize);
  addTearDown(tester.view.resetDevicePixelRatio);

  final messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  messenger.setMockMethodCallHandler(SystemChannels.platform_views,
      (call) async {
    final arguments = call.arguments as Map;
    return switch (call.method) {
      'create' => arguments['hybrid'] == true ? null : arguments['id'],
      'resize' => {'width': arguments['width'], 'height': arguments['height']},
      _ => null,
    };
  });
  addTearDown(() =>
      messenger.setMockMethodCallHandler(SystemChannels.platform_views, null));

  await tester.pumpWidget(ProviderScope(overrides: [
    mapAccessProvider.overrideWith((ref) async => MapAccess.ready),
    sessionProvider.overrideWith(_SignedInSession.new),
    devicesProvider.overrideWith((ref) async => []),
    nfcReaderProvider.overrideWith((ref) => nfcReader),
    if (apiClient != null) apiClientProvider.overrideWith((ref) => apiClient),
  ], child: const BklApp()));
  await tester.pumpAndSettle();
}

void main() {
  testWidgets('绑定页点击 NFC 读取后自动填入并提交后端绑定', (tester) async {
    const tag = BindTag(
      deviceId: 'BKL-2026-990001',
      claimCode: '7QK2M5XJ4TZP6RWN',
    );
    final nfc = _FakeNfcReader(scanResult: tag);
    final api = _RecordingBindApi();

    await _pumpSignedInApp(tester, nfcReader: nfc, apiClient: api);

    await tester.tap(find.byWidgetPredicate(
        (widget) => widget is Icon && widget.semanticLabel == '绑定设备'));
    await tester.pumpAndSettle();

    await tester.tap(find.text('贴近读取 NFC'));
    await tester.pumpAndSettle();

    expect(nfc.scanCalls, 1);
    expect(
      tester
          .widget<CupertinoTextField>(find.byType(CupertinoTextField).at(0))
          .controller!
          .text,
      'BKL-2026-990001',
    );
    expect(
      tester
          .widget<CupertinoTextField>(find.byType(CupertinoTextField).at(1))
          .controller!
          .text,
      '7QK2M5XJ4TZP6RWN',
    );
    expect(find.text('已读取 NFC 标签，请核对车身编号后确认绑定'), findsOneWidget);

    await tester.tap(find.widgetWithText(CupertinoButton, '确认绑定'));
    await tester.pumpAndSettle();

    expect(api.lastDeviceId, 'BKL-2026-990001');
    expect(api.lastClaimCode, '7QK2M5XJ4TZP6RWN');
    expect(find.text('绑定成功'), findsOneWidget);
    expect(find.text('BKL-2026-990001'), findsOneWidget);
  });

  testWidgets('NFC 未开启或标签无效时展示明确错误文案', (tester) async {
    final nfc = _FakeNfcReader(
      scanError: const NfcException('请先在手机设置中开启 NFC', code: 'nfc_disabled'),
    );

    await _pumpSignedInApp(tester, nfcReader: nfc);

    await tester.tap(find.byWidgetPredicate(
        (widget) => widget is Icon && widget.semanticLabel == '绑定设备'));
    await tester.pumpAndSettle();

    await tester.tap(find.text('贴近读取 NFC'));
    await tester.pumpAndSettle();

    expect(find.text('请先在手机设置中开启 NFC'), findsOneWidget);
  });

  testWidgets('系统级 NFC 触碰事件直接打开预填绑定页', (tester) async {
    final nfc = _FakeNfcReader();
    await _pumpSignedInApp(tester, nfcReader: nfc);

    nfc.emitIncoming(const BindTag(
      deviceId: 'BKL-2026-990001',
      claimCode: '7QK2M5XJ4TZP6RWN',
    ));
    await tester.pumpAndSettle();

    expect(find.text('添加你的车辆'), findsOneWidget);
    expect(
      tester
          .widget<CupertinoTextField>(find.byType(CupertinoTextField).at(0))
          .controller!
          .text,
      'BKL-2026-990001',
    );
    expect(
      tester
          .widget<CupertinoTextField>(find.byType(CupertinoTextField).at(1))
          .controller!
          .text,
      '7QK2M5XJ4TZP6RWN',
    );
  });

  testWidgets('冷启动携带 NFC 绑定标签时自动打开预填绑定页', (tester) async {
    final nfc = _FakeNfcReader(
      initialTag: const BindTag(
        deviceId: 'BKL-2026-990001',
        claimCode: '7QK2M5XJ4TZP6RWN',
      ),
    );
    await _pumpSignedInApp(tester, nfcReader: nfc);

    expect(find.text('添加你的车辆'), findsOneWidget);
    expect(
      tester
          .widget<CupertinoTextField>(find.byType(CupertinoTextField).at(0))
          .controller!
          .text,
      'BKL-2026-990001',
    );
  });

  test('PlatformNfcReader 通过 bkl/nfc 通道解析合法与非法标签', () async {
    const channel = MethodChannel('bkl/nfc');
    final messenger =
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
    String? mockReturn =
        'https://api.bycicle-locating.top/bind?d=BKL-2026-990001&c=7qk2m5xj4tzp6rwn';
    messenger.setMockMethodCallHandler(channel, (call) async {
      if (call.method == 'startScan') return mockReturn;
      if (call.method == 'takePendingUri') return mockReturn;
      return null;
    });
    addTearDown(() => messenger.setMockMethodCallHandler(channel, null));

    final reader = PlatformNfcReader(channel: channel);
    addTearDown(reader.dispose);

    final tag = await reader.readBindTag();
    expect(tag?.deviceId, 'BKL-2026-990001');
    expect(tag?.claimCode, '7QK2M5XJ4TZP6RWN');

    mockReturn = 'https://example.com/not-a-bind-tag';
    await expectLater(
      reader.readBindTag(),
      throwsA(isA<NfcException>().having((e) => e.code, 'code', 'invalid_tag')),
    );

    mockReturn = null;
    expect(await reader.readBindTag(), isNull);
  });
}
