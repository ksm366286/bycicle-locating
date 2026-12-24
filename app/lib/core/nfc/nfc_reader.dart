/// NFC 绑定标签的读取与解析。契约见 docs/pairing.md §2–§3。
///
/// 标签是 **ST25DV16K**（ISO/IEC 15693，NFC Forum **Type 5**），内容为 NDEF URI：
/// `https://<domain>/bind?d=<deviceId>&c=<claimCode>`。
///
/// 实现要点：
/// - Android 原生通道（`bkl/nfc`）同时支持前台 `enableReaderMode`（显式开启
///   `FLAG_READER_NFC_V` 读 ISO 15693 并带 `NfcV` 逐块兜底）与系统
///   `NDEF_DISCOVERED` 触碰唤起；
/// - 本文件只负责"读到的文本 → BindTag"，不负责调后端、也不做本地授权判断。
library;

import 'dart:async';

import 'package:flutter/services.dart';

/// 从标签解析出的绑定材料。
///
/// ⚠️ `claimCode` 属于敏感数据：不要写日志、不要放进埋点。
/// 它**不是一次性使用**——设备已绑定期间失效，解绑后原码恢复可用（docs/pairing.md §3）。
class BindTag {
  const BindTag({required this.deviceId, required this.claimCode});

  final String deviceId;
  final String claimCode;

  @override
  String toString() => 'BindTag(deviceId: $deviceId)';
}

/// NFC 读取错误。文案面向用户，不包含任何敏感标签载荷。
class NfcException implements Exception {
  const NfcException(this.message, {this.code});

  final String message;
  final String? code;

  @override
  String toString() => 'NfcException(code=$code): $message';
}

/// NFC 读取能力。用接口而不是直接依赖平台通道，便于替换实现与在测试中伪造。
abstract class NfcReader {
  /// 系统级 NFC 触碰唤起 App 时收到的绑定标签流。
  Stream<BindTag> get incomingTags;

  /// 冷启动时通过 NFC 触碰带入的绑定标签（取出后即清空）。
  Future<BindTag?> takeInitialTag();

  /// 等待用户触碰标签。用户主动取消时返回 null；无 NFC、未开启或标签无效抛出 [NfcException]。
  Future<BindTag?> readBindTag();

  /// 取消当前等待中的 NFC 读取。
  Future<void> cancelRead();

  /// 释放内部资源。
  void dispose();
}

/// 非 Android 或尚未接入实现时的占位读取器。
class UnimplementedNfcReader implements NfcReader {
  const UnimplementedNfcReader();

  @override
  Stream<BindTag> get incomingTags => const Stream<BindTag>.empty();

  @override
  Future<BindTag?> takeInitialTag() async => null;

  @override
  Future<BindTag?> readBindTag() async {
    throw const NfcException('当前平台不支持 NFC 读取，请手动输入', code: 'nfc_unsupported');
  }

  @override
  Future<void> cancelRead() async {}

  @override
  void dispose() {}
}

/// 基于原生 MethodChannel(`bkl/nfc`) 的 NFC 读取实现（Android ISO 15693 / Type 5）。
class PlatformNfcReader implements NfcReader {
  PlatformNfcReader({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel('bkl/nfc') {
    _channel.setMethodCallHandler(_onNativeCall);
  }

  final MethodChannel _channel;
  final StreamController<BindTag> _incoming =
      StreamController<BindTag>.broadcast();
  bool _disposed = false;

  Future<void> _onNativeCall(MethodCall call) async {
    if (_disposed) return;
    if (call.method == 'onTagUri' && call.arguments is String) {
      final tag = BindTagParser.fromText(call.arguments as String);
      if (tag != null && !_incoming.isClosed) {
        _incoming.add(tag);
      }
    }
  }

  @override
  Stream<BindTag> get incomingTags => _incoming.stream;

  @override
  Future<BindTag?> takeInitialTag() async {
    try {
      final raw = await _channel.invokeMethod<String>('takePendingUri');
      if (raw == null || raw.trim().isEmpty) return null;
      return BindTagParser.fromText(raw);
    } on MissingPluginException {
      return null;
    } on PlatformException {
      return null;
    }
  }

  @override
  Future<BindTag?> readBindTag() async {
    try {
      final raw = await _channel.invokeMethod<String>('startScan');
      if (raw == null) return null;
      final tag = BindTagParser.fromText(raw);
      if (tag == null) {
        throw const NfcException('未识别到有效的车辆绑定标签', code: 'invalid_tag');
      }
      return tag;
    } on MissingPluginException {
      throw const NfcException('当前平台不支持 NFC 读取，请手动输入', code: 'nfc_unsupported');
    } on PlatformException catch (e) {
      throw NfcException(
        e.message ?? 'NFC 读取失败，请重试',
        code: e.code,
      );
    }
  }

  @override
  Future<void> cancelRead() async {
    try {
      await _channel.invokeMethod<void>('stopScan');
    } on MissingPluginException {
      // 非支持平台或单元测试环境忽略
    } on PlatformException {
      // 忽略取消时的状态误差
    }
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    _channel.setMethodCallHandler(null);
    unawaited(_incoming.close());
  }
}

/// 标签解析器。纯函数，可脱离插件单测。
class BindTagParser {
  const BindTagParser._();

  /// 与后端 deviceId 规则保持一致（见 backend/internal/protocol）。
  static final RegExp _deviceIdPattern =
      RegExp(r'^[A-Za-z0-9][A-Za-z0-9_-]{5,63}$');

  /// 声明码是 16 位 Base32（后端用同一规则校验）。
  static final RegExp _claimCodePattern = RegExp(r'^[A-Z2-7]{16}$');

  /// 解析 URI。任何不合规输入返回 null，由调用方提示"标签无效"。
  static BindTag? fromUri(Uri uri) {
    if (uri.scheme.isNotEmpty && uri.scheme != 'https') {
      return null;
    }
    if (uri.path != '/bind') {
      return null;
    }
    final deviceId = uri.queryParameters['d'];
    final rawCode = uri.queryParameters['c'];
    if (deviceId == null || rawCode == null) {
      return null;
    }
    if (!_deviceIdPattern.hasMatch(deviceId)) {
      return null;
    }
    final claimCode = rawCode.toUpperCase();
    if (!_claimCodePattern.hasMatch(claimCode)) {
      return null;
    }
    return BindTag(deviceId: deviceId, claimCode: claimCode);
  }

  /// 从原始文本（NFC 记录内容或剪贴板）解析。
  static BindTag? fromText(String text) {
    final uri = Uri.tryParse(text.trim());
    if (uri == null) {
      return null;
    }
    return fromUri(uri);
  }
}
