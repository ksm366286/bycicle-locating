import 'dart:async';

import 'package:bkl_app/app.dart';
import 'package:bkl_app/core/api/api_client.dart';
import 'package:bkl_app/core/providers.dart';
import 'package:bkl_app/core/session.dart';
import 'package:bkl_app/core/theme/app_surface.dart';
import 'package:dio/dio.dart';
import 'package:flutter/cupertino.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

const _device = DeviceView(
    id: 'BKL-2026-990001', model: 'BKL1', state: 'CLAIMED', bound: true);
const _secondDevice = DeviceView(
    id: 'BKL-2026-990002',
    model: 'BKL1',
    state: 'CLAIMED',
    bound: true,
    label: '测试车辆二');

DeviceTrackPoint _point(int seq,
        {double speed = 5, DeviceView device = _device}) =>
    DeviceTrackPoint(
      deviceId: device.id,
      seq: seq,
      ts: DateTime.utc(2026, 11, 20, 7, 10, seq),
      lat: 31.23 + seq * .0001,
      lon: 121.47,
      speedMps: speed,
      courseDeg: 90,
      fix: 3,
    );

class _TestSession extends SessionController {
  @override
  Future<String?> build() async => 'first-test-session';

  void change(String? token) => state = AsyncData(token);
}

class _TestApi extends ApiClient {
  _TestApi({required this.location, this.track = const []});

  final Future<DeviceTrackPoint?> Function(String deviceId) location;
  final List<DeviceTrackPoint> track;
  int locationReads = 0;
  CancelToken? lastLocationToken;

  @override
  Future<DeviceTrackPoint?> fetchLocation(String deviceId,
      {CancelToken? cancelToken}) {
    locationReads++;
    lastLocationToken = cancelToken;
    return location(deviceId);
  }

  @override
  Future<List<DeviceTrackPoint>> fetchTrack(String deviceId,
      {DateTime? since, int limit = 500, CancelToken? cancelToken}) async {
    return track;
  }
}

class _NativeMap {
  _NativeMap() {
    _messenger.setMockMethodCallHandler(_sdk, (call) async {
      expect(call.method, 'status');
      return 'ready';
    });
    _messenger.setMockMethodCallHandler(SystemChannels.platform_views,
        (call) async {
      final arguments = call.arguments as Map;
      final id = arguments['id'] as int;
      switch (call.method) {
        case 'create':
          expect(arguments['viewType'], 'bkl/amap-view');
          created.add(id);
          active.add(id);
          final channel = _channel(id);
          _messenger.setMockMethodCallHandler(channel, (call) async {
            expect(call.method, 'update');
            updates[id] = Map<String, Object?>.from(call.arguments as Map);
            return null;
          });
          addTearDown(() => _messenger.setMockMethodCallHandler(channel, null));
          return arguments['hybrid'] == true ? null : id;
        case 'dispose':
          active.remove(id);
          return null;
        case 'resize':
          return {'width': arguments['width'], 'height': arguments['height']};
      }
      return null;
    });
    addTearDown(() {
      _messenger.setMockMethodCallHandler(_sdk, null);
      _messenger.setMockMethodCallHandler(SystemChannels.platform_views, null);
    });
  }

  static const _sdk = MethodChannel('bkl/amap');
  static final _messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  final created = <int>[];
  final active = <int>{};
  final updates = <int, Map<String, Object?>>{};

  static MethodChannel _channel(int id) => MethodChannel('bkl/amap-view/$id');
  Map<String, Object?> get current => updates[active.single] ?? {};
}

Finder get _map => find.byWidgetPredicate((widget) =>
    widget is PlatformViewLink && widget.viewType == 'bkl/amap-view');

Future<({ProviderContainer container, _NativeMap map})> _mount(
    WidgetTester tester, _TestApi first,
    {_TestApi? second, List<DeviceView> devices = const [_device]}) async {
  final map = _NativeMap();
  final container = ProviderContainer(overrides: [
    sessionProvider.overrideWith(_TestSession.new),
    devicesProvider.overrideWith((ref) async =>
        ref.watch(sessionProvider).valueOrNull == null ? [] : devices),
    apiClientProvider.overrideWith((ref) =>
        ref.watch(sessionProvider).valueOrNull == 'second-test-session'
            ? second!
            : first),
  ]);
  addTearDown(container.dispose);
  await tester.pumpWidget(
      UncontrolledProviderScope(container: container, child: const BklApp()));
  await tester.pump();
  return (container: container, map: map);
}

void main() {
  testWidgets('未绑定车辆时显示底图，切换面板保留原生地图', (tester) async {
    final api = _TestApi(location: (_) async => null);
    final (:map, container: _) = await _mount(tester, api, devices: const []);
    await tester.pumpAndSettle();

    final tabs = find.byType(CupertinoTabBar);
    expect(find.text('尚未绑定车辆'), findsOneWidget);
    expect(_map, findsOneWidget);
    expect(tester.getSize(_map),
        tester.getSize(find.byType(CupertinoPageScaffold)));
    final originalView = map.created.single;
    expect(map.current['location'], isNull);
    expect(api.locationReads, 0);

    for (final label in ['骑行记录', '设置', '我的车']) {
      await tester.tap(find.descendant(of: tabs, matching: find.text(label)));
      await tester.pumpAndSettle();
      expect(_map, findsOneWidget);
      expect(map.created, [originalView]);
      expect(map.active, {originalView});
    }
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('没有位置时保留底图并在车辆详情显示状态', (tester) async {
    final empty = _TestApi(location: (_) async => null);
    final (:map, container: _) = await _mount(tester, empty);
    await tester.pumpAndSettle();
    expect(find.text('暂无位置'), findsNothing);
    expect(empty.locationReads, 1);
    expect(_map, findsOneWidget);
    expect(map.current['location'], isNull);
    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(find.text('暂无位置'), findsOneWidget);
    expect(map.current['location'], isNull);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('高德地图接收车辆点与轨迹，上报信息显示在车辆管理', (tester) async {
    final first = _point(1);
    final second = _point(2);
    final api = _TestApi(location: (_) async => second, track: [first, second]);
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();
    expect(map.current['location'], [second.lat, second.lon]);
    expect(map.current['track'], [
      [first.lat, first.lon],
      [second.lat, second.lon],
    ]);
    expect(map.current['focusVehicle'], isFalse);
    expect(find.text('18.0 km/h'), findsNothing);
    expect(find.textContaining('上报时间'), findsNothing);
    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(find.text('车辆管理'), findsOneWidget);
    expect(
        find.ancestor(
            of: find.text('车辆管理'),
            matching: find.byType(DraggableScrollableSheet)),
        findsOneWidget);
    expect(find.textContaining('上报时间'), findsOneWidget);
    expect(find.text('18.0 km/h'), findsOneWidget);
    expect(tester.takeException(), isNull);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('切换会话时清除同编号车辆的上次位置并取消旧请求', (tester) async {
    final oldResponse = Completer<DeviceTrackPoint?>();
    var firstCall = true;
    final first = _TestApi(location: (_) async {
      if (firstCall) {
        firstCall = false;
        return _point(2);
      }
      return oldResponse.future;
    });
    final next = Completer<DeviceTrackPoint?>();
    final second = _TestApi(location: (_) => next.future);
    final (:container, :map) = await _mount(tester, first, second: second);
    await tester.pumpAndSettle();
    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(find.text('18.0 km/h'), findsOneWidget);
    expect(map.current['location'], [_point(2).lat, _point(2).lon]);

    await tester.pump(const Duration(seconds: 10));
    await tester.pump();
    final oldRequest = first.lastLocationToken;
    expect(first.locationReads, 2);
    (container.read(sessionProvider.notifier) as _TestSession)
        .change('second-test-session');
    await tester.pump();
    await tester.pump();
    expect(find.text('18.0 km/h'), findsNothing);
    expect(oldRequest?.isCancelled, isTrue);
    expect(map.current['location'], isNull);

    oldResponse.complete(_point(3));
    next.complete(_point(4, speed: 10));
    await tester.pumpAndSettle();
    expect(find.text('36.0 km/h'), findsOneWidget);
    expect(find.text('18.0 km/h'), findsNothing);
    expect(map.current['location'], [_point(4).lat, _point(4).lon]);
    (container.read(sessionProvider.notifier) as _TestSession).change(null);
    await tester.pumpAndSettle();
    expect(_map, findsNothing);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('切换浮动面板保留地图实例并继续刷新', (tester) async {
    final api = _TestApi(location: (_) async => _point(2));
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();
    expect(api.locationReads, 1);
    final tabBar = find.byType(CupertinoTabBar);
    final originalView = map.created.single;

    var reads = 1;
    for (final (index, label) in [(1, '骑行记录'), (2, '设置'), (0, '我的车')]) {
      await tester.tap(find.descendant(of: tabBar, matching: find.text(label)));
      await tester.pumpAndSettle();
      expect(tester.widget<CupertinoTabBar>(tabBar).currentIndex, index);
      expect(_map, findsOneWidget);
      expect(map.created, [originalView]);
      expect(map.current['focusVehicle'], isFalse);

      await tester.pump(const Duration(seconds: 10));
      await tester.pumpAndSettle();
      reads++;
      expect(api.locationReads, reads);
    }
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('位置加载失败时可重试', (tester) async {
    final pending = Completer<DeviceTrackPoint?>();
    var firstRequest = true;
    final api = _TestApi(location: (_) {
      if (firstRequest) {
        firstRequest = false;
        return pending.future;
      }
      return Future.value(null);
    });
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();
    final originalView = map.created.single;
    await tester.tap(find.text('管理车辆'));
    await tester.pump();
    pending.completeError(ApiException('位置暂时无法读取'));
    await tester.pumpAndSettle();
    expect(find.text('无法加载位置'), findsOneWidget);
    expect(map.created, [originalView]);
    expect(map.current['location'], isNull);
    final retry = find.text('重试');
    await tester.ensureVisible(retry);
    await tester.pumpAndSettle();
    await tester.tap(retry);
    await tester.pumpAndSettle();
    expect(api.locationReads, 2);
    expect(find.text('暂无位置'), findsOneWidget);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('用两个响应中序号最大的点显示位置和车速', (tester) async {
    final newer = _point(3, speed: 10);
    final api = _TestApi(
      location: (_) async => _point(2),
      track: [_point(2), newer],
    );
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();
    expect(map.current['location'], [newer.lat, newer.lon]);
    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(find.text('36.0 km/h'), findsOneWidget);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('短屏展开时给相机中心上下各留出车辆标记半径', (tester) async {
    tester.view.physicalSize = const Size(640, 360);
    tester.view.devicePixelRatio = 1;
    tester.view.padding = const FakeViewPadding(top: 24, bottom: 16);
    addTearDown(tester.view.resetPhysicalSize);
    addTearDown(tester.view.resetDevicePixelRatio);
    addTearDown(tester.view.resetPadding);
    final api = _TestApi(location: (_) async => _point(1));
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();
    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();

    final panel =
        find.ancestor(of: find.text('车辆管理'), matching: find.byType(AppSurface));
    final centerY =
        tester.getTopLeft(_map).dy + (map.current['cameraCenterY'] as double);
    expect(centerY - 24, greaterThanOrEqualTo(26));
    expect(
        tester.getTopLeft(panel.first).dy - centerY, greaterThanOrEqualTo(26));
  });

  testWidgets('从车辆详情切换标签时保留地图焦点', (tester) async {
    final api = _TestApi(location: (_) async => _point(1));
    final (:map, container: _) = await _mount(tester, api);
    await tester.pumpAndSettle();

    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(map.current['focusVehicle'], isTrue);
    final view = map.created.single;

    for (final tab in ['骑行记录', '设置', '我的车']) {
      await tester.tap(find.descendant(
          of: find.byType(CupertinoTabBar), matching: find.text(tab)));
      await tester.pumpAndSettle();
      expect(map.current['focusVehicle'], isTrue);
      expect(map.created, [view]);
    }
    expect(find.text('车辆管理'), findsOneWidget);
    await tester.pumpWidget(const SizedBox.shrink());
  });

  testWidgets('打开车辆详情、选车和关闭时切换地图焦点', (tester) async {
    final first = _point(2);
    final second = _point(5, device: _secondDevice);
    final api =
        _TestApi(location: (id) async => id == _device.id ? first : second);
    final (:map, container: _) =
        await _mount(tester, api, devices: const [_device, _secondDevice]);
    await tester.pumpAndSettle();
    final originalView = map.created.single;
    expect(map.current['focusVehicle'], isFalse);

    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    expect(map.current['focusVehicle'], isTrue);
    expect(map.current['animate'], isTrue);
    expect(map.current['deviceId'], _device.id);
    expect(map.current['location'], [first.lat, first.lon]);
    final panel =
        find.ancestor(of: find.text('车辆管理'), matching: find.byType(AppSurface));
    final panelTop = tester.getTopLeft(panel.first).dy;
    final mapTop = tester.getTopLeft(_map).dy;
    final cameraCenterY = map.current['cameraCenterY'];
    expect(cameraCenterY, isA<double>());
    expect((cameraCenterY as double) + mapTop, lessThan(panelTop));

    final sheet = tester.widget<DraggableScrollableSheet>(
        find.byType(DraggableScrollableSheet));
    sheet.controller!.jumpTo(.75);
    await tester.pumpAndSettle();
    expect(map.current['cameraCenterY'], cameraCenterY);

    await tester
        .tap(find.widgetWithText(CupertinoListTile, _secondDevice.label!));
    await tester.pumpAndSettle();
    expect(map.current['focusVehicle'], isTrue);
    expect(map.current['deviceId'], _secondDevice.id);
    expect(map.current['location'], [second.lat, second.lon]);
    expect(map.current['animate'], isTrue);
    final raisedCenterY = map.current['cameraCenterY'] as double;
    expect(raisedCenterY, lessThan(cameraCenterY));
    expect(raisedCenterY + mapTop, lessThan(tester.getTopLeft(panel.first).dy));

    await tester.tap(find.byWidgetPredicate(
        (widget) => widget is Icon && widget.semanticLabel == '返回车辆列表'));
    await tester.pumpAndSettle();
    expect(map.current['focusVehicle'], isFalse);
    expect(map.current['animate'], isTrue);
    expect(map.created, [originalView]);
    expect(find.text('我的车'), findsNWidgets(2));
    expect(find.text('车辆管理'), findsNothing);

    await tester.tap(find.text('管理车辆'));
    await tester.pumpAndSettle();
    await tester.binding.handlePopRoute();
    await tester.pumpAndSettle();
    expect(find.text('我的车'), findsNWidgets(2));
    expect(map.current['focusVehicle'], isFalse);
    expect(map.created, [originalView]);
    await tester.pumpWidget(const SizedBox.shrink());
  });
}
