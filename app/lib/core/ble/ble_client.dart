/// BLE 近场状态与找车客户端。契约见 docs/pairing.md §5–§6。
///
/// ⚠️ 边界：BLE 只提供"连接状态 / 在附近 / 响铃找车"，**不提供绑定或解绑能力**，
/// 也不得用 RSSI 作为布防、撤防或任何安全判定的依据。
library;

import 'dart:async';

import 'package:flutter/services.dart';

import 'ble_proximity.dart';

export 'ble_proximity.dart';

/// BLE 操作异常（文案面向用户，不暴露底层异常栈）。
class BleException implements Exception {
  const BleException(this.message, {this.code});

  final String message;
  final String? code;

  @override
  String toString() => 'BleException(code=$code): $message';
}

/// 一次近场状态快照。
class BleStatus {
  const BleStatus({
    required this.deviceId,
    required this.connected,
    this.rssiDbm,
    this.smoothedRssiDbm,
    this.estimatedDistanceM,
    this.signalStrength = 0,
    this.isNearby = false,
    this.zone = BleProximityZone.searching,
    this.batteryPercent,
    this.gpsFix,
    this.online,
  });

  final String deviceId;
  final bool connected;
  final int? rssiDbm;
  final double? smoothedRssiDbm;
  final double? estimatedDistanceM;
  final double signalStrength;

  /// 是否"在车旁边"（已经过 -65/-78 dBm 滞回与连续 3 采样去抖）。
  /// 仅用于 UI 文案与"找我的车"按钮高亮，见 pairing.md §6。
  final bool isNearby;
  final BleProximityZone zone;
  final int? batteryPercent;
  final bool? gpsFix;
  final bool? online;
}

/// BLE 客户端接口。用接口隔离平台通道，便于测试中注入伪造信号流。
abstract class BleClient {
  /// 订阅某设备的近场状态。取消订阅后应停止扫描与 GATT 轮询。
  Stream<BleStatus> watchStatus(String deviceId);

  /// 触发车辆提示音找车（local-cmd op=find）。
  Future<void> findBike(String deviceId,
      {Duration duration = const Duration(seconds: 10)});

  /// 请求 Android 蓝牙近场权限；返回最新状态字符串（ready/bluetooth_off/permission/unsupported）。
  Future<String> requestPermission();

  /// 打开系统蓝牙设置页。
  Future<void> openBluetoothSettings();

  Future<void> dispose();
}

/// 非支持平台或单元测试兜底实现。
class UnimplementedBleClient implements BleClient {
  const UnimplementedBleClient();

  @override
  Stream<BleStatus> watchStatus(String deviceId) {
    return Stream<BleStatus>.value(
      BleStatus(
        deviceId: deviceId,
        connected: false,
        zone: BleProximityZone.unavailable,
      ),
    );
  }

  @override
  Future<void> findBike(String deviceId,
      {Duration duration = const Duration(seconds: 10)}) async {
    throw const BleException('当前平台不支持蓝牙近场找车', code: 'unsupported');
  }

  @override
  Future<String> requestPermission() async => 'unsupported';

  @override
  Future<void> openBluetoothSettings() async {}

  @override
  Future<void> dispose() async {}
}

/// 基于原生 MethodChannel(`bkl/ble`) 的 Android BLE 近场实现。
class PlatformBleClient implements BleClient {
  PlatformBleClient({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel('bkl/ble') {
    _channel.setMethodCallHandler(_onNativeCall);
  }

  final MethodChannel _channel;
  bool _disposed = false;

  String? _activeDeviceId;
  StreamController<BleStatus>? _activeController;
  BleProximityTracker _tracker = BleProximityTracker();
  Timer? _staleTimer;

  Future<void> _onNativeCall(MethodCall call) async {
    if (_disposed || call.method != 'onStatus' || call.arguments is! Map) {
      return;
    }
    final map = Map<String, Object?>.from(call.arguments as Map);
    final deviceId = map['deviceId'] as String?;
    final controller = _activeController;
    if (deviceId == null ||
        deviceId != _activeDeviceId ||
        controller == null ||
        controller.isClosed) {
      return;
    }

    final state = (map['state'] as String?) ?? 'searching';
    final connected = (map['connected'] as bool?) ?? false;
    final rssi = (map['rssiDbm'] as num?)?.toInt();
    final battery = (map['batteryPercent'] as num?)?.toInt();
    final gpsFix = map['gpsFix'] as bool?;
    final online = map['online'] as bool?;

    if (state == 'bluetooth_off' ||
        state == 'permission' ||
        state == 'unsupported') {
      _staleTimer?.cancel();
      _tracker.reset();
      final zone = switch (state) {
        'bluetooth_off' => BleProximityZone.bluetoothOff,
        'permission' => BleProximityZone.permissionRequired,
        _ => BleProximityZone.unavailable,
      };
      controller.add(BleStatus(
        deviceId: deviceId,
        connected: false,
        zone: zone,
      ));
      return;
    }

    if (rssi == null) {
      if (!connected) {
        _staleTimer?.cancel();
        _tracker.reset();
      }
      controller.add(BleStatus(
        deviceId: deviceId,
        connected: connected,
        isNearby: _tracker.isNearby,
        zone: BleProximityZone.searching,
        batteryPercent: battery,
        gpsFix: gpsFix,
        online: online,
      ));
      return;
    }

    final snap = _tracker.addSample(rssi);
    _resetStaleTimer(deviceId, connected, battery, gpsFix, online);
    controller.add(BleStatus(
      deviceId: deviceId,
      connected: connected,
      rssiDbm: snap.rawRssiDbm,
      smoothedRssiDbm: snap.smoothedRssiDbm,
      estimatedDistanceM: snap.estimatedDistanceM,
      signalStrength: snap.signalStrength,
      isNearby: snap.isNearby,
      zone: snap.zone,
      batteryPercent: battery,
      gpsFix: gpsFix,
      online: online,
    ));
  }

  void _resetStaleTimer(
    String deviceId,
    bool connected,
    int? battery,
    bool? gpsFix,
    bool? online,
  ) {
    _staleTimer?.cancel();
    _staleTimer = Timer(const Duration(seconds: 6), () {
      final controller = _activeController;
      if (_disposed ||
          deviceId != _activeDeviceId ||
          controller == null ||
          controller.isClosed) {
        return;
      }
      _tracker.reset();
      controller.add(BleStatus(
        deviceId: deviceId,
        connected: connected,
        zone: BleProximityZone.searching,
        batteryPercent: battery,
        gpsFix: gpsFix,
        online: online,
      ));
    });
  }

  @override
  Stream<BleStatus> watchStatus(String deviceId) {
    late final StreamController<BleStatus> controller;
    controller = StreamController<BleStatus>(
      onListen: () {
        if (_disposed) {
          unawaited(controller.close());
          return;
        }
        _stopActiveWatch();
        _activeDeviceId = deviceId;
        _activeController = controller;
        _tracker = BleProximityTracker();
        unawaited(_startNativeWatch(deviceId, controller));
      },
      onCancel: () {
        if (_activeController == controller) {
          _stopActiveWatch();
        }
      },
    );
    return controller.stream;
  }

  Future<void> _startNativeWatch(
    String deviceId,
    StreamController<BleStatus> controller,
  ) async {
    try {
      await _channel.invokeMethod<void>('startWatch', {'deviceId': deviceId});
    } on MissingPluginException {
      if (!controller.isClosed) {
        controller.add(BleStatus(
          deviceId: deviceId,
          connected: false,
          zone: BleProximityZone.unavailable,
        ));
      }
    } on PlatformException {
      if (!controller.isClosed) {
        controller.add(BleStatus(
          deviceId: deviceId,
          connected: false,
          zone: BleProximityZone.unavailable,
        ));
      }
    }
  }

  void _stopActiveWatch() {
    _staleTimer?.cancel();
    _staleTimer = null;
    _activeDeviceId = null;
    _activeController = null;
    _tracker.reset();
    unawaited(_invokeStop());
  }

  Future<void> _invokeStop() async {
    try {
      await _channel.invokeMethod<void>('stopWatch');
    } on MissingPluginException {
      // 测试或非 Android 平台忽略
    } on PlatformException {
      // 忽略关闭时的状态差异
    }
  }

  @override
  Future<void> findBike(
    String deviceId, {
    Duration duration = const Duration(seconds: 10),
  }) async {
    try {
      await _channel.invokeMethod<void>('findBike', {
        'deviceId': deviceId,
        'durationSeconds': duration.inSeconds.clamp(1, 60),
      });
    } on MissingPluginException {
      throw const BleException('当前平台不支持蓝牙找车', code: 'unsupported');
    } on PlatformException catch (e) {
      throw BleException(e.message ?? '找车指令发送失败，请靠近车辆重试', code: e.code);
    }
  }

  @override
  Future<String> requestPermission() async {
    try {
      final status = await _channel.invokeMethod<String>('requestPermission');
      return status ?? 'unsupported';
    } on MissingPluginException {
      return 'unsupported';
    } on PlatformException {
      return 'permission';
    }
  }

  @override
  Future<void> openBluetoothSettings() async {
    try {
      await _channel.invokeMethod<void>('openBluetoothSettings');
    } on MissingPluginException {
      // 忽略
    } on PlatformException {
      // 忽略
    }
  }

  @override
  Future<void> dispose() async {
    if (_disposed) return;
    _disposed = true;
    _staleTimer?.cancel();
    _staleTimer = null;
    _channel.setMethodCallHandler(null);
    await _invokeStop();
    final c = _activeController;
    _activeController = null;
    _activeDeviceId = null;
    if (c != null && !c.isClosed) {
      await c.close();
    }
  }
}
