import 'dart:math' as math;

import 'package:flutter/cupertino.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:go_router/go_router.dart';

import '../../../core/api/api_client.dart';
import '../../../core/ble/ble_client.dart';
import '../../../core/log.dart';
import '../../../core/providers.dart';

/// 类 AirTag / Apple「查找」风格的蓝牙近场查找全屏页。
///
/// 交互要点：
/// - 实时订阅 BLE RSSI，经 -65/-78 dBm 滞回与连续 3 采样去抖后切换视觉分区；
/// - 背景色、中心脉冲雷达圆环与距离读数随信号强弱平滑过渡；
/// - 切入「车在附近」/「就在手边」时触发触觉反馈，高亮「播放声音」找车按钮；
/// - 安全边界：只用于近场查找与响铃提示，绝不写入后端，也不作防盗/授权依据。
class FindBikePage extends ConsumerStatefulWidget {
  const FindBikePage({super.key, required this.device});

  final DeviceView device;

  @override
  ConsumerState<FindBikePage> createState() => _FindBikePageState();
}

class _FindBikePageState extends ConsumerState<FindBikePage>
    with SingleTickerProviderStateMixin, WidgetsBindingObserver {
  late final AnimationController _pulse;
  BleProximityZone? _lastZone;
  bool _ringing = false;
  String? _actionNote;
  bool _actionIsError = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _pulse = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 2200),
    )..repeat();
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state != AppLifecycleState.resumed || !mounted) return;
    final zone =
        ref.read(deviceBleStatusProvider(widget.device.id)).valueOrNull?.zone;
    if (zone == BleProximityZone.bluetoothOff ||
        zone == BleProximityZone.permissionRequired) {
      ref.invalidate(deviceBleStatusProvider(widget.device.id));
    }
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    _pulse.dispose();
    super.dispose();
  }

  void _onZoneChanged(BleProximityZone zone) {
    if (_lastZone == zone) return;
    final prev = _lastZone;
    _lastZone = zone;
    if (prev == null) return;
    if (zone == BleProximityZone.here) {
      HapticFeedback.heavyImpact();
    } else if (zone == BleProximityZone.nearby &&
        prev != BleProximityZone.here) {
      HapticFeedback.mediumImpact();
    } else if (zone == BleProximityZone.far &&
        prev == BleProximityZone.searching) {
      HapticFeedback.selectionClick();
    }
  }

  Future<void> _playSound() async {
    if (_ringing) return;
    setState(() {
      _ringing = true;
      _actionNote = '正在向车辆发送提示音指令…';
      _actionIsError = false;
    });
    HapticFeedback.mediumImpact();
    try {
      await ref.read(bleClientProvider).findBike(widget.device.id);
      logInfo('BLE 找车响铃成功', widget.device.id);
      if (!mounted) return;
      setState(() {
        _actionNote = '车辆正在播放提示音';
        _actionIsError = false;
      });
    } on BleException catch (e) {
      if (!mounted) return;
      HapticFeedback.heavyImpact();
      setState(() {
        _actionNote = e.message;
        _actionIsError = true;
      });
    } finally {
      if (mounted) {
        setState(() => _ringing = false);
      }
    }
  }

  Future<void> _requestPermission() async {
    await ref.read(bleClientProvider).requestPermission();
    if (mounted) {
      ref.invalidate(deviceBleStatusProvider(widget.device.id));
    }
  }

  Future<void> _openBluetoothSettings() async {
    await ref.read(bleClientProvider).openBluetoothSettings();
  }

  void _retryScan() {
    ref.invalidate(deviceBleStatusProvider(widget.device.id));
  }

  @override
  Widget build(BuildContext context) {
    final asyncStatus = ref.watch(deviceBleStatusProvider(widget.device.id));
    final status = asyncStatus.valueOrNull ??
        BleStatus(
          deviceId: widget.device.id,
          connected: false,
          zone: BleProximityZone.searching,
        );
    _onZoneChanged(status.zone);

    final theme = _ZoneVisual.fromStatus(status);
    final disableAnim = MediaQuery.disableAnimationsOf(context);
    final displayTitle = widget.device.displayName;

    return CupertinoPageScaffold(
      backgroundColor: theme.topColor,
      child: AnimatedContainer(
        duration:
            disableAnim ? Duration.zero : const Duration(milliseconds: 550),
        curve: Curves.easeOutCubic,
        decoration: BoxDecoration(
          gradient: LinearGradient(
            begin: Alignment.topCenter,
            end: Alignment.bottomCenter,
            colors: [theme.topColor, theme.bottomColor],
          ),
        ),
        child: SafeArea(
          child: Padding(
            padding: const EdgeInsets.fromLTRB(24, 16, 24, 20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                _Header(
                  title: displayTitle,
                  deviceId: widget.device.id,
                  connected: status.connected,
                  rssiDbm: status.rssiDbm,
                ),
                Expanded(
                  child: Center(
                    child: AnimatedBuilder(
                      animation: _pulse,
                      builder: (context, _) => CustomPaint(
                        size: const Size(260, 260),
                        painter: _ProximityRadarPainter(
                          progress: disableAnim ? 0.35 : _pulse.value,
                          strength: status.signalStrength,
                          accent: theme.ringColor,
                          isNearby: status.isNearby,
                          active: status.zone == BleProximityZone.searching ||
                              status.zone == BleProximityZone.far ||
                              status.zone == BleProximityZone.nearby ||
                              status.zone == BleProximityZone.here,
                        ),
                      ),
                    ),
                  ),
                ),
                _DistanceReadout(status: status, visual: theme),
                if (status.zone == BleProximityZone.bluetoothOff) ...[
                  const SizedBox(height: 16),
                  Row(
                    mainAxisAlignment: MainAxisAlignment.center,
                    children: [
                      CupertinoButton(
                        color: CupertinoColors.white.withValues(alpha: 0.22),
                        borderRadius: BorderRadius.circular(20),
                        padding: const EdgeInsets.symmetric(
                            horizontal: 20, vertical: 10),
                        onPressed: _openBluetoothSettings,
                        child: const Text('打开蓝牙设置',
                            style: TextStyle(
                                color: CupertinoColors.white,
                                fontWeight: FontWeight.w600)),
                      ),
                      const SizedBox(width: 12),
                      CupertinoButton(
                        color: CupertinoColors.white.withValues(alpha: 0.14),
                        borderRadius: BorderRadius.circular(20),
                        padding: const EdgeInsets.symmetric(
                            horizontal: 18, vertical: 10),
                        onPressed: _retryScan,
                        child: const Text('重新搜索',
                            style: TextStyle(color: CupertinoColors.white)),
                      ),
                    ],
                  ),
                ] else if (status.zone ==
                    BleProximityZone.permissionRequired) ...[
                  const SizedBox(height: 16),
                  Center(
                    child: CupertinoButton(
                      color: CupertinoColors.white.withValues(alpha: 0.22),
                      borderRadius: BorderRadius.circular(20),
                      padding: const EdgeInsets.symmetric(
                          horizontal: 22, vertical: 10),
                      onPressed: _requestPermission,
                      child: const Text('授予蓝牙权限',
                          style: TextStyle(
                              color: CupertinoColors.white,
                              fontWeight: FontWeight.w600)),
                    ),
                  ),
                ],
                if (_actionNote != null)
                  Padding(
                    padding: const EdgeInsets.only(top: 12),
                    child: Text(
                      _actionNote!,
                      textAlign: TextAlign.center,
                      style: TextStyle(
                        fontSize: 14,
                        fontWeight: FontWeight.w500,
                        color: _actionIsError
                            ? const Color(0xFFFFD6D6)
                            : CupertinoColors.white.withValues(alpha: 0.92),
                      ),
                    ),
                  ),
                const SizedBox(height: 24),
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceEvenly,
                  children: [
                    _CircleControl(
                      icon: CupertinoIcons.speaker_2_fill,
                      label: _ringing ? '发送中' : '播放声音',
                      highlighted: status.isNearby || status.connected,
                      busy: _ringing,
                      onPressed: status.connected ? _playSound : null,
                    ),
                    _CircleControl(
                      icon: CupertinoIcons.xmark,
                      label: '关闭',
                      highlighted: false,
                      onPressed: () =>
                          context.canPop() ? context.pop() : context.go('/map'),
                    ),
                  ],
                ),
                const SizedBox(height: 18),
                Text(
                  '蓝牙近场与距离估算仅用于找车提示，不作为防盗或授权依据。',
                  textAlign: TextAlign.center,
                  style: TextStyle(
                    fontSize: 12,
                    color: CupertinoColors.white.withValues(alpha: 0.68),
                  ),
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }
}

class _Header extends StatelessWidget {
  const _Header({
    required this.title,
    required this.deviceId,
    required this.connected,
    required this.rssiDbm,
  });

  final String title;
  final String deviceId;
  final bool connected;
  final int? rssiDbm;

  @override
  Widget build(BuildContext context) {
    final pillText = connected
        ? (rssiDbm != null ? '已连接 · $rssiDbm dBm' : '已连接蓝牙')
        : (rssiDbm != null ? '已发现 · $rssiDbm dBm' : '正在寻找附近蓝牙');
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      children: [
        Row(
          children: [
            Text(
              '近场查找',
              style: TextStyle(
                fontSize: 14,
                fontWeight: FontWeight.w600,
                color: CupertinoColors.white.withValues(alpha: 0.78),
              ),
            ),
            const Spacer(),
            Container(
              padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 6),
              decoration: BoxDecoration(
                color: CupertinoColors.white.withValues(alpha: 0.16),
                borderRadius: BorderRadius.circular(14),
              ),
              child: Text(
                pillText,
                style: const TextStyle(
                  fontSize: 12,
                  fontWeight: FontWeight.w600,
                  color: CupertinoColors.white,
                ),
              ),
            ),
          ],
        ),
        const SizedBox(height: 6),
        Text(
          title,
          maxLines: 1,
          overflow: TextOverflow.ellipsis,
          style: const TextStyle(
            fontSize: 26,
            fontWeight: FontWeight.w700,
            color: CupertinoColors.white,
          ),
        ),
        if (title != deviceId)
          Padding(
            padding: const EdgeInsets.only(top: 2),
            child: Text(
              deviceId,
              style: TextStyle(
                fontSize: 13,
                color: CupertinoColors.white.withValues(alpha: 0.68),
              ),
            ),
          ),
      ],
    );
  }
}

class _DistanceReadout extends StatelessWidget {
  const _DistanceReadout({required this.status, required this.visual});

  final BleStatus status;
  final _ZoneVisual visual;

  @override
  Widget build(BuildContext context) {
    final distance = status.estimatedDistanceM;
    final headline = switch (status.zone) {
      BleProximityZone.bluetoothOff => '蓝牙未开启',
      BleProximityZone.permissionRequired => '需要蓝牙权限',
      BleProximityZone.unavailable => '暂不支持蓝牙',
      BleProximityZone.searching => '正在搜索信号',
      BleProximityZone.far ||
      BleProximityZone.nearby ||
      BleProximityZone.here =>
        distance == null
            ? '正在测距'
            : (distance < 1.0
                ? '约 ${distance.toStringAsFixed(1)} 米'
                : '约 ${distance.toStringAsFixed(distance < 10 ? 1 : 0)} 米'),
    };
    return Column(
      children: [
        Text(
          headline,
          textAlign: TextAlign.center,
          style: const TextStyle(
            fontSize: 42,
            fontWeight: FontWeight.w700,
            letterSpacing: -0.5,
            color: CupertinoColors.white,
          ),
        ),
        const SizedBox(height: 6),
        Text(
          visual.subtitle,
          textAlign: TextAlign.center,
          style: TextStyle(
            fontSize: 18,
            fontWeight: FontWeight.w500,
            color: CupertinoColors.white.withValues(alpha: 0.90),
          ),
        ),
      ],
    );
  }
}

class _CircleControl extends StatelessWidget {
  const _CircleControl({
    required this.icon,
    required this.label,
    required this.highlighted,
    this.busy = false,
    this.onPressed,
  });

  final IconData icon;
  final String label;
  final bool highlighted;
  final bool busy;
  final VoidCallback? onPressed;

  @override
  Widget build(BuildContext context) {
    final enabled = onPressed != null && !busy;
    final bg = highlighted && enabled
        ? CupertinoColors.white
        : CupertinoColors.white.withValues(alpha: enabled ? 0.22 : 0.10);
    final fg = highlighted && enabled
        ? const Color(0xFF0E6F3A)
        : CupertinoColors.white.withValues(alpha: enabled ? 1.0 : 0.45);
    return CupertinoButton(
      padding: EdgeInsets.zero,
      onPressed: enabled ? onPressed : null,
      child: Column(
        mainAxisSize: MainAxisSize.min,
        children: [
          Container(
            width: 68,
            height: 68,
            decoration: BoxDecoration(
              color: bg,
              shape: BoxShape.circle,
            ),
            child: Center(
              child: busy
                  ? CupertinoActivityIndicator(color: fg)
                  : Icon(icon, size: 28, color: fg),
            ),
          ),
          const SizedBox(height: 8),
          Text(
            label,
            style: TextStyle(
              fontSize: 13,
              fontWeight: FontWeight.w500,
              color: CupertinoColors.white
                  .withValues(alpha: enabled ? 0.95 : 0.55),
            ),
          ),
        ],
      ),
    );
  }
}

class _ZoneVisual {
  const _ZoneVisual({
    required this.topColor,
    required this.bottomColor,
    required this.ringColor,
    required this.subtitle,
  });

  final Color topColor;
  final Color bottomColor;
  final Color ringColor;
  final String subtitle;

  static _ZoneVisual fromStatus(BleStatus status) {
    return switch (status.zone) {
      BleProximityZone.here => const _ZoneVisual(
          topColor: Color(0xFF199E54),
          bottomColor: Color(0xFF0F6B38),
          ringColor: Color(0xFFFFFFFF),
          subtitle: '就在手边 · 可直接播放声音确认',
        ),
      BleProximityZone.nearby => const _ZoneVisual(
          topColor: Color(0xFF1D8F5A),
          bottomColor: Color(0xFF125A3C),
          ringColor: Color(0xFFE7FFF0),
          subtitle: '车在附近 · 继续微调靠近',
        ),
      BleProximityZone.far => const _ZoneVisual(
          topColor: Color(0xFF1B5566),
          bottomColor: Color(0xFF102E3B),
          ringColor: Color(0xFF8BE2F5),
          subtitle: '信号较弱 · 请四处走动靠近车辆',
        ),
      BleProximityZone.bluetoothOff => const _ZoneVisual(
          topColor: Color(0xFF333B46),
          bottomColor: Color(0xFF1D2229),
          ringColor: Color(0xFFB4C0CE),
          subtitle: '打开手机蓝牙后即可感应车辆近场信号',
        ),
      BleProximityZone.permissionRequired => const _ZoneVisual(
          topColor: Color(0xFF333B46),
          bottomColor: Color(0xFF1D2229),
          ringColor: Color(0xFFB4C0CE),
          subtitle: '授权附近设备权限以连接车辆蓝牙',
        ),
      BleProximityZone.unavailable => const _ZoneVisual(
          topColor: Color(0xFF333B46),
          bottomColor: Color(0xFF1D2229),
          ringColor: Color(0xFFB4C0CE),
          subtitle: '当前环境不支持低功耗蓝牙扫描',
        ),
      BleProximityZone.searching => const _ZoneVisual(
          topColor: Color(0xFF21313E),
          bottomColor: Color(0xFF121B24),
          ringColor: Color(0xFF9AC2D8),
          subtitle: '请靠近车辆并保持蓝牙开启…',
        ),
    };
  }
}

class _ProximityRadarPainter extends CustomPainter {
  const _ProximityRadarPainter({
    required this.progress,
    required this.strength,
    required this.accent,
    required this.isNearby,
    required this.active,
  });

  final double progress;
  final double strength;
  final Color accent;
  final bool isNearby;
  final bool active;

  @override
  void paint(Canvas canvas, Size size) {
    final center = Offset(size.width / 2, size.height / 2);
    final maxRadius = math.min(size.width, size.height) / 2;

    // 静态参考同心圆
    final guidePaint = Paint()
      ..style = PaintingStyle.stroke
      ..strokeWidth = 1.2
      ..color = accent.withValues(alpha: 0.16);
    for (final factor in const [0.42, 0.70, 0.96]) {
      canvas.drawCircle(center, maxRadius * factor, guidePaint);
    }

    // 脉冲雷达波纹（随信号强度增强发光与密度）
    if (active) {
      const waveCount = 3;
      for (var i = 0; i < waveCount; i++) {
        final phase = (progress + i / waveCount) % 1.0;
        final radius = maxRadius * (0.20 + phase * 0.78);
        final alpha = (1.0 - phase) * (isNearby ? 0.50 : 0.28);
        final wavePaint = Paint()
          ..style = PaintingStyle.stroke
          ..strokeWidth = isNearby ? 3.0 : 2.0
          ..color = accent.withValues(alpha: alpha.clamp(0.0, 1.0));
        canvas.drawCircle(center, radius, wavePaint);
      }
    }

    // 中心实心信标圆：越近越大越亮（AirTag 视觉隐喻）
    final coreRadius = maxRadius * (0.18 + strength * 0.26);
    final haloPaint = Paint()
      ..style = PaintingStyle.fill
      ..color = accent.withValues(alpha: isNearby ? 0.28 : 0.16);
    canvas.drawCircle(center, coreRadius * 1.35, haloPaint);

    final corePaint = Paint()
      ..style = PaintingStyle.fill
      ..color = accent.withValues(alpha: isNearby ? 0.96 : 0.75);
    canvas.drawCircle(center, coreRadius, corePaint);
  }

  @override
  bool shouldRepaint(covariant _ProximityRadarPainter oldDelegate) =>
      oldDelegate.progress != progress ||
      oldDelegate.strength != strength ||
      oldDelegate.accent != accent ||
      oldDelegate.isNearby != isNearby ||
      oldDelegate.active != active;
}
