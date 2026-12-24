import 'dart:async';

import 'package:bkl_app/app.dart';
import 'package:bkl_app/core/api/api_client.dart';
import 'package:bkl_app/core/ble/ble_client.dart';
import 'package:bkl_app/core/map_access.dart';
import 'package:bkl_app/core/providers.dart';
import 'package:bkl_app/core/session.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

class _SignedInSession extends SessionController {
  @override
  Future<String?> build() async => 'ble-test-token';
}

class _FakeBleClient implements BleClient {
  final StreamController<BleStatus> _stream =
      StreamController<BleStatus>.broadcast();
  int watchCalls = 0;
  int findCalls = 0;
  String? lastFindDeviceId;
  BleException? findError;

  void emit(BleStatus status) => _stream.add(status);

  @override
  Stream<BleStatus> watchStatus(String deviceId) {
    watchCalls++;
    return _stream.stream;
  }

  @override
  Future<void> findBike(String deviceId,
      {Duration duration = const Duration(seconds: 10)}) async {
    findCalls++;
    lastFindDeviceId = deviceId;
    if (findError != null) throw findError!;
  }

  @override
  Future<String> requestPermission() async => 'ready';

  @override
  Future<void> openBluetoothSettings() async {}

  @override
  Future<void> dispose() async {
    await _stream.close();
  }
}

class _EmptyTelemetryApi extends ApiClient {
  @override
  Future<DeviceTrackPoint?> fetchLocation(String deviceId,
          {cancelToken}) async =>
      null;

  @override
  Future<List<DeviceTrackPoint>> fetchTrack(String deviceId,
          {DateTime? since, int limit = 500, cancelToken}) async =>
      const [];
}

void main() {
  group('BleProximityTracker 滞回与去抖', () {
    test('必须连续 3 个采样大于 -65 dBm 才进入车在附近', () {
      final t = BleProximityTracker();
      expect(t.addSample(-60).isNearby, isFalse);
      expect(t.addSample(-58).isNearby, isFalse);
      // 边界 -65 不满足严格大于，打断连续计数
      expect(t.addSample(-65).isNearby, isFalse);
      expect(t.addSample(-62).isNearby, isFalse);
      expect(t.addSample(-61).isNearby, isFalse);
      final third = t.addSample(-60);
      expect(third.isNearby, isTrue);
      expect(third.zone, BleProximityZone.nearby);
    });

    test('进入后在 -78..-65 dBm 滞回死区内不翻转，连续 3 次小于 -78 才退出', () {
      final t = BleProximityTracker();
      for (final r in [-50, -50, -50]) {
        t.addSample(r);
      }
      expect(t.isNearby, isTrue);
      expect(t.addSample(-50).zone, BleProximityZone.here);

      // 死区内反复波动保持在附近
      for (final r in [-70, -75, -78, -66, -77]) {
        expect(t.addSample(r).isNearby, isTrue);
      }

      // 连续 2 次低于 -78 仍不退出，中间被 -72 打断则清零计数
      expect(t.addSample(-82).isNearby, isTrue);
      expect(t.addSample(-85).isNearby, isTrue);
      expect(t.addSample(-72).isNearby, isTrue);

      // 连续 3 次严格小于 -78 dBm 才退出
      expect(t.addSample(-80).isNearby, isTrue);
      expect(t.addSample(-81).isNearby, isTrue);
      final exited = t.addSample(-84);
      expect(exited.isNearby, isFalse);
      expect(exited.zone, BleProximityZone.far);
    });

    test('距离估算单调且被钳位在合理展示范围', () {
      final t = BleProximityTracker();
      final near = t.estimateDistanceMeters(-45);
      final mid = t.estimateDistanceMeters(-60);
      final far = t.estimateDistanceMeters(-90);
      expect(near, lessThan(mid));
      expect(mid, lessThan(far));
      expect(t.estimateDistanceMeters(-10), 0.2);
      expect(t.estimateDistanceMeters(-120), 30.0);
    });
  });

  testWidgets('类 AirTag 近场查找页展示距离变化并支持响铃找车', (tester) async {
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
        'resize' => {
            'width': arguments['width'],
            'height': arguments['height']
          },
        _ => null,
      };
    });
    addTearDown(() => messenger.setMockMethodCallHandler(
        SystemChannels.platform_views, null));

    final ble = _FakeBleClient();
    addTearDown(ble.dispose);
    const bike = DeviceView(
      id: 'BKL-2026-990001',
      model: 'BKL1',
      state: 'CLAIMED',
      bound: true,
    );

    await tester.pumpWidget(ProviderScope(overrides: [
      mapAccessProvider.overrideWith((ref) async => MapAccess.ready),
      sessionProvider.overrideWith(_SignedInSession.new),
      devicesProvider.overrideWith((ref) async => const [bike]),
      apiClientProvider.overrideWith((ref) => _EmptyTelemetryApi()),
      bleClientProvider.overrideWith((ref) => ble),
    ], child: const BklApp()));
    await tester.pumpAndSettle();

    await tester.tap(find.text('蓝牙近场查找'));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));

    expect(find.text('近场查找'), findsOneWidget);
    expect(find.text('正在搜索信号'), findsOneWidget);

    ble.emit(const BleStatus(
      deviceId: 'BKL-2026-990001',
      connected: true,
      rssiDbm: -48,
      smoothedRssiDbm: -48,
      estimatedDistanceM: 0.4,
      signalStrength: 0.94,
      isNearby: true,
      zone: BleProximityZone.here,
    ));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 600));

    expect(find.text('约 0.4 米'), findsOneWidget);
    expect(find.text('就在手边 · 可直接播放声音确认'), findsOneWidget);
    expect(find.text('已连接 · -48 dBm'), findsOneWidget);

    await tester.tap(find.text('播放声音'));
    await tester.pump();
    expect(ble.findCalls, 1);
    expect(ble.lastFindDeviceId, 'BKL-2026-990001');
    expect(find.text('车辆正在播放提示音'), findsOneWidget);

    await tester.tap(find.text('关闭'));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    expect(find.text('蓝牙近场查找'), findsOneWidget);
  });

  testWidgets('近场查找页在蓝牙关闭后回到前台会自动重新扫描', (tester) async {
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
        'resize' => {
            'width': arguments['width'],
            'height': arguments['height']
          },
        _ => null,
      };
    });
    addTearDown(() => messenger.setMockMethodCallHandler(
        SystemChannels.platform_views, null));

    final ble = _FakeBleClient();
    addTearDown(ble.dispose);
    const bike = DeviceView(
      id: 'BKL-2026-990001',
      model: 'BKL1',
      state: 'CLAIMED',
      bound: true,
    );

    await tester.pumpWidget(ProviderScope(overrides: [
      mapAccessProvider.overrideWith((ref) async => MapAccess.ready),
      sessionProvider.overrideWith(_SignedInSession.new),
      devicesProvider.overrideWith((ref) async => const [bike]),
      apiClientProvider.overrideWith((ref) => _EmptyTelemetryApi()),
      bleClientProvider.overrideWith((ref) => ble),
    ], child: const BklApp()));
    await tester.pumpAndSettle();

    await tester.tap(find.text('蓝牙近场查找'));
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 400));
    expect(ble.watchCalls, 1);

    ble.emit(const BleStatus(
      deviceId: 'BKL-2026-990001',
      connected: false,
      zone: BleProximityZone.bluetoothOff,
    ));
    await tester.pump();
    expect(find.text('蓝牙未开启'), findsOneWidget);

    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.paused);
    tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
    await tester.pump();
    expect(ble.watchCalls, 2);
  });
}
