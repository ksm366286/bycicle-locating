import 'dart:async';

import 'package:flutter/cupertino.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../../core/api/api_client.dart';
import '../../../core/log.dart';
import '../../../core/providers.dart';

const _viewType = 'bkl/amap-view';

class MapBackdrop extends ConsumerStatefulWidget {
  const MapBackdrop({
    super.key,
    required this.focusVehicle,
    required this.readCameraCenterY,
  });

  final bool focusVehicle;
  final ValueGetter<double> readCameraCenterY;

  @override
  ConsumerState<MapBackdrop> createState() => _MapBackdropState();
}

class _MapBackdropState extends ConsumerState<MapBackdrop> {
  late final Timer _refreshTimer;

  @override
  void initState() {
    super.initState();
    _refreshTimer = Timer.periodic(const Duration(seconds: 10), (_) {
      final lifecycle = WidgetsBinding.instance.lifecycleState;
      if (lifecycle != null && lifecycle != AppLifecycleState.resumed) return;
      final target = ref.read(selectedTelemetryTargetProvider);
      if (target == null ||
          ref.read(deviceLocationProvider(target)).isLoading ||
          ref.read(deviceTrackProvider(target)).isLoading) {
        return;
      }
      refreshDeviceTelemetry(ref, target);
    });
  }

  @override
  void dispose() {
    _refreshTimer.cancel();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final target = ref.watch(selectedTelemetryTargetProvider);
    final telemetry = target == null
        ? null
        : ref.watch(deviceTelemetryProvider(target)).valueOrNull;
    final location = telemetry?.current ??
        (target == null
            ? null
            : ref.watch(deviceLocationProvider(target)).valueOrNull);
    final client = ref.watch(apiClientProvider);
    return _AmapView(
      // 会话切换时清除上一账号的车辆覆盖物和相机视角。
      key: ObjectKey(client),
      focusVehicle: widget.focusVehicle,
      readCameraCenterY: widget.readCameraCenterY,
      deviceId: target?.deviceId,
      location: location,
      track: telemetry?.track ?? const [],
      animate: !MediaQuery.disableAnimationsOf(context),
    );
  }
}

class _AmapView extends StatefulWidget {
  const _AmapView({
    super.key,
    required this.focusVehicle,
    required this.readCameraCenterY,
    required this.deviceId,
    required this.location,
    required this.track,
    required this.animate,
  });

  final bool focusVehicle;
  final ValueGetter<double> readCameraCenterY;
  final String? deviceId;
  final DeviceTrackPoint? location;
  final List<DeviceTrackPoint> track;
  final bool animate;

  @override
  State<_AmapView> createState() => _AmapViewState();
}

class _AmapViewState extends State<_AmapView> {
  MethodChannel? _channel;
  late double _cameraCenterY = widget.readCameraCenterY();

  @override
  void didUpdateWidget(covariant _AmapView oldWidget) {
    super.didUpdateWidget(oldWidget);
    final focusChanged = widget.focusVehicle != oldWidget.focusVehicle ||
        (widget.focusVehicle && widget.deviceId != oldWidget.deviceId);
    if (focusChanged) {
      _cameraCenterY = widget.readCameraCenterY();
    }
    if (focusChanged ||
        widget.deviceId != oldWidget.deviceId ||
        widget.location != oldWidget.location ||
        !listEquals(widget.track, oldWidget.track) ||
        widget.animate != oldWidget.animate) {
      unawaited(_sync());
    }
  }

  Future<void> _sync() async {
    final location = widget.location;
    try {
      await _channel?.invokeMethod<void>('update', {
        'focusVehicle': widget.focusVehicle,
        'cameraCenterY': _cameraCenterY,
        'deviceId': widget.deviceId,
        'location': location == null ? null : [location.lat, location.lon],
        'track': [
          for (final point in widget.track) [point.lat, point.lon],
        ],
        'animate': widget.animate,
      });
    } on PlatformException catch (error) {
      logWarn('高德地图视角更新失败', error.code);
    } on MissingPluginException {
      logWarn('高德地图视图已断开');
    }
  }

  // TextureMapView 内部用 OpenGL TextureView 渲染；默认 AndroidView(TLHC) 在部分机型
  // 上缩放/平移后不会触发 PlatformViewWrapper 重绘而卡在旧帧，改用 Hybrid Composition。
  @override
  Widget build(BuildContext context) => PlatformViewLink(
        viewType: _viewType,
        surfaceFactory: (context, controller) => AndroidViewSurface(
          controller: controller as AndroidViewController,
          gestureRecognizers: const {
            Factory<EagerGestureRecognizer>(EagerGestureRecognizer.new),
          },
          hitTestBehavior: PlatformViewHitTestBehavior.opaque,
        ),
        onCreatePlatformView: (params) =>
            PlatformViewsService.initExpensiveAndroidView(
          id: params.id,
          viewType: _viewType,
          layoutDirection: TextDirection.ltr,
          onFocus: () => params.onFocusChanged(true),
        )
              ..addOnPlatformViewCreatedListener((id) {
                params.onPlatformViewCreated(id);
                if (!mounted) return;
                _channel = MethodChannel('$_viewType/$id');
                unawaited(_sync());
              })
              ..create(),
      );
}
