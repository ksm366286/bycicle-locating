import 'dart:async';

import 'package:flutter/cupertino.dart';
import 'package:flutter_localizations/flutter_localizations.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import 'core/nfc/nfc_reader.dart';
import 'core/providers.dart';
import 'core/router/app_router.dart';
import 'core/theme/app_theme.dart';

/// 应用根组件。负责主题、路由以及系统级 NFC 触碰入站转发。
class BklApp extends ConsumerStatefulWidget {
  const BklApp({super.key});

  @override
  ConsumerState<BklApp> createState() => _BklAppState();
}

class _BklAppState extends ConsumerState<BklApp> {
  StreamSubscription<BindTag>? _nfcSub;

  @override
  void initState() {
    super.initState();
    final reader = ref.read(nfcReaderProvider);
    _nfcSub = reader.incomingTags.listen(_openBindTag);
    unawaited(_consumeInitialTag(reader));
  }

  Future<void> _consumeInitialTag(NfcReader reader) async {
    final tag = await reader.takeInitialTag();
    if (tag != null && mounted) {
      _openBindTag(tag);
    }
  }

  void _openBindTag(BindTag tag) {
    if (!mounted) return;
    final router = ref.read(appRouterProvider);
    final target = Uri(
      path: '/bind',
      queryParameters: {'d': tag.deviceId, 'c': tag.claimCode},
    ).toString();
    final currentPath = router.routeInformationProvider.value.uri.path;
    if (currentPath == '/bind' || currentPath == '/device/pair') {
      router.pushReplacement(target);
    } else if (currentPath == '/login') {
      router.go(target);
    } else {
      router.push(target);
    }
  }

  @override
  void dispose() {
    unawaited(_nfcSub?.cancel());
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final router = ref.watch(appRouterProvider);
    return CupertinoApp.router(
      title: '自行车定位',
      debugShowCheckedModeBanner: false,
      theme: AppTheme.cupertino,
      routerConfig: router,
      // 当前只有中文文案；补上系统字符串（文本选择菜单、返回按钮等）的中文。
      localizationsDelegates: const [
        GlobalMaterialLocalizations.delegate,
        GlobalWidgetsLocalizations.delegate,
        GlobalCupertinoLocalizations.delegate,
      ],
      supportedLocales: const [Locale('zh', 'CN')],
      builder: (context, child) => DefaultTextStyle.merge(
        style: const TextStyle(letterSpacing: AppTheme.tracking),
        child: child ?? const SizedBox.shrink(),
      ),
    );
  }
}
