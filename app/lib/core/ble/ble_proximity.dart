import 'dart:math' as math;

import '../env.dart';

/// 近场查找视觉分区（仅用于 UI 提示与找车体验，绝不作为防盗或授权判据）。
enum BleProximityZone {
  unavailable,
  bluetoothOff,
  permissionRequired,
  searching,
  far,
  nearby,
  here,
}

/// 单次滤波与滞回判定结果。
class BleProximitySnapshot {
  const BleProximitySnapshot({
    required this.isNearby,
    required this.zone,
    this.rawRssiDbm,
    this.smoothedRssiDbm,
    this.estimatedDistanceM,
    this.signalStrength = 0,
  });

  final bool isNearby;
  final BleProximityZone zone;
  final int? rawRssiDbm;
  final double? smoothedRssiDbm;
  final double? estimatedDistanceM;

  /// 0.0..1.0 归一化信号强度，用于雷达波纹与颜色插值。
  final double signalStrength;
}

/// 严格按 docs/pairing.md §6 实现的近场滞回与去抖判定器。
///
/// - 进入"车在附近"：连续 [debounceSamples]（默认 3）次采样严格大于 [enterDbm]（-65 dBm）；
/// - 退出"车在附近"：连续 [debounceSamples]（默认 3）次采样严格小于 [exitDbm]（-78 dBm）；
/// - 滞回死区（-78..-65 dBm）内保持原状态并重置切换计数，防止边界反复抖动；
/// - 同时维护中值 + EMA 平滑 RSSI，仅用于类 AirTag 的视觉距离估算与雷达动画。
class BleProximityTracker {
  BleProximityTracker({
    this.enterDbm = Env.bleRssiEnterDbm,
    this.exitDbm = Env.bleRssiExitDbm,
    this.debounceSamples = Env.bleProximitySamples,
    this.hereDbm = -52,
    this.txPowerAt1mDbm = -59,
    this.pathLossExponent = 2.2,
  });

  final int enterDbm;
  final int exitDbm;
  final int debounceSamples;
  final int hereDbm;
  final int txPowerAt1mDbm;
  final double pathLossExponent;

  bool _isNearby = false;
  int _enterStreak = 0;
  int _exitStreak = 0;
  final List<int> _window = <int>[];
  double? _emaRssi;

  bool get isNearby => _isNearby;

  void reset() {
    _isNearby = false;
    _enterStreak = 0;
    _exitStreak = 0;
    _window.clear();
    _emaRssi = null;
  }

  BleProximitySnapshot addSample(int rssiDbm) {
    if (!_isNearby) {
      _exitStreak = 0;
      if (rssiDbm > enterDbm) {
        _enterStreak++;
        if (_enterStreak >= debounceSamples) {
          _isNearby = true;
          _enterStreak = 0;
        }
      } else {
        _enterStreak = 0;
      }
    } else {
      _enterStreak = 0;
      if (rssiDbm < exitDbm) {
        _exitStreak++;
        if (_exitStreak >= debounceSamples) {
          _isNearby = false;
          _exitStreak = 0;
        }
      } else {
        _exitStreak = 0;
      }
    }

    _window.add(rssiDbm);
    if (_window.length > 5) {
      _window.removeAt(0);
    }
    final sorted = List<int>.of(_window)..sort();
    final median = sorted[sorted.length ~/ 2].toDouble();
    final smoothed =
        _emaRssi == null ? median : (_emaRssi! * 0.65 + median * 0.35);
    _emaRssi = smoothed;

    final distance = estimateDistanceMeters(smoothed);
    final strength = ((smoothed + 95.0) / 50.0).clamp(0.0, 1.0);
    final zone = !_isNearby
        ? BleProximityZone.far
        : (smoothed >= hereDbm
            ? BleProximityZone.here
            : BleProximityZone.nearby);

    return BleProximitySnapshot(
      isNearby: _isNearby,
      zone: zone,
      rawRssiDbm: rssiDbm,
      smoothedRssiDbm: smoothed,
      estimatedDistanceM: distance,
      signalStrength: strength,
    );
  }

  /// 对数路径损耗模型估算距离（米，仅供参考）。
  double estimateDistanceMeters(double rssiDbm) {
    final exponent = (txPowerAt1mDbm - rssiDbm) / (10.0 * pathLossExponent);
    final raw = math.pow(10.0, exponent).toDouble();
    return raw.clamp(0.2, 30.0);
  }
}
