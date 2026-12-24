package top.byciclelocating.app

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.nfc.NdefMessage
import android.nfc.NdefRecord
import android.nfc.NfcAdapter
import android.nfc.Tag
import android.nfc.tech.Ndef
import android.nfc.tech.NfcV
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import com.amap.api.maps.MapsInitializer
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import io.flutter.plugin.common.StandardMessageCodec
import io.flutter.plugin.platform.PlatformView
import io.flutter.plugin.platform.PlatformViewFactory
import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets

class MainActivity : FlutterActivity() {
    private val mapPreferences by lazy { getSharedPreferences("bkl_amap", MODE_PRIVATE) }
    private val hasMapKey by lazy {
        packageManager.getApplicationInfo(packageName, PackageManager.GET_META_DATA)
            .metaData?.getString("com.amap.api.v2.apikey").orEmpty().isNotBlank()
    }
    private val nfcAdapter: NfcAdapter? by lazy { NfcAdapter.getDefaultAdapter(this) }

    private var mapChannel: MethodChannel? = null
    private var nfcChannel: MethodChannel? = null
    private var bleChannel: MethodChannel? = null
    private var bleController: BleProximityController? = null
    private var activeMap: AmapPlatformView? = null
    private var resumed = false
    private var locationResult: MethodChannel.Result? = null
    private var blePermissionResult: MethodChannel.Result? = null
    private var nfcScanResult: MethodChannel.Result? = null
    private var nfcReaderActive = false
    private var pendingNfcUri: String? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        extractBindUri(intent)?.let { pendingNfcUri = it }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        val uri = extractBindUri(intent) ?: return
        val activeScan = nfcScanResult
        if (activeScan != null) {
            stopNfcReaderMode()
            nfcScanResult = null
            activeScan.success(uri)
            return
        }
        val channel = nfcChannel
        if (channel != null) {
            channel.invokeMethod("onTagUri", uri)
        } else {
            pendingNfcUri = uri
        }
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        val messenger = flutterEngine.dartExecutor.binaryMessenger
        mapChannel = MethodChannel(messenger, "bkl/amap").apply {
            setMethodCallHandler { call, result ->
                when (call.method) {
                    "status" -> result.success(mapStatus())
                    "agree" -> {
                        if (hasMapKey) {
                            mapPreferences.edit().putBoolean("privacy_agreed", true).apply()
                        }
                        result.success(null)
                    }
                    "requestLocation" -> requestMapLocation(result)
                    "openSettings" -> {
                        startActivity(Intent(
                            Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                            Uri.fromParts("package", packageName, null),
                        ))
                        result.success(null)
                    }
                    else -> result.notImplemented()
                }
            }
        }
        nfcChannel = MethodChannel(messenger, "bkl/nfc").apply {
            setMethodCallHandler { call, result ->
                when (call.method) {
                    "isAvailable" -> result.success(nfcStatus())
                    "takePendingUri" -> {
                        val uri = pendingNfcUri
                        pendingNfcUri = null
                        result.success(uri)
                    }
                    "startScan" -> startNfcScan(result)
                    "stopScan" -> {
                        cancelNfcScan()
                        result.success(null)
                    }
                    "openNfcSettings" -> {
                        val target = Intent(Settings.ACTION_NFC_SETTINGS)
                        if (target.resolveActivity(packageManager) != null) {
                            startActivity(target)
                        } else {
                            startActivity(Intent(Settings.ACTION_WIRELESS_SETTINGS))
                        }
                        result.success(null)
                    }
                    else -> result.notImplemented()
                }
            }
        }
        bleController = BleProximityController(applicationContext) { payload ->
            bleChannel?.invokeMethod("onStatus", payload)
        }
        bleChannel = MethodChannel(messenger, "bkl/ble").apply {
            setMethodCallHandler { call, result ->
                val ble = bleController
                when (call.method) {
                    "status" -> result.success(ble?.status() ?: "unsupported")
                    "requestPermission" -> requestBlePermission(result)
                    "openBluetoothSettings" -> {
                        startActivity(Intent(Settings.ACTION_BLUETOOTH_SETTINGS))
                        result.success(null)
                    }
                    "startWatch" -> {
                        val deviceId = call.argument<String>("deviceId")
                        if (deviceId.isNullOrBlank()) {
                            result.error("invalid_arg", "缺少设备编号", null)
                        } else {
                            ble?.startWatch(deviceId)
                            result.success(null)
                        }
                    }
                    "stopWatch" -> {
                        ble?.stopWatch()
                        result.success(null)
                    }
                    "findBike" -> {
                        val deviceId = call.argument<String>("deviceId")
                        val duration = call.argument<Int>("durationSeconds") ?: 10
                        if (deviceId.isNullOrBlank() || ble == null) {
                            result.error("invalid_arg", "缺少设备编号", null)
                        } else {
                            ble.findBike(deviceId, duration, result)
                        }
                    }
                    else -> result.notImplemented()
                }
            }
        }
        flutterEngine.platformViewsController.registry.registerViewFactory(
            "bkl/amap-view",
            object : PlatformViewFactory(StandardMessageCodec.INSTANCE) {
                override fun create(context: Context, viewId: Int, args: Any?): PlatformView {
                    check(mapStatus() == "ready") { "高德地图尚未启用" }
                    MapsInitializer.updatePrivacyShow(applicationContext, true, true)
                    MapsInitializer.updatePrivacyAgree(applicationContext, true)
                    activeMap?.dispose()
                    return AmapPlatformView(context, viewId, messenger, ::onMapDisposed).also { view ->
                        activeMap = view
                        if (resumed) resumeMap(view)
                    }
                }
            },
        )
    }

    override fun cleanUpFlutterEngine(flutterEngine: FlutterEngine) {
        locationResult?.error("activity_detached", "定位授权已中断", null)
        locationResult = null
        blePermissionResult?.error("activity_detached", "蓝牙授权已中断", null)
        blePermissionResult = null
        bleController?.dispose()
        bleController = null
        bleChannel?.setMethodCallHandler(null)
        bleChannel = null
        cancelNfcScan()
        mapChannel?.setMethodCallHandler(null)
        mapChannel = null
        nfcChannel?.setMethodCallHandler(null)
        nfcChannel = null
        super.cleanUpFlutterEngine(flutterEngine)
    }

    override fun onResume() {
        super.onResume()
        resumed = true
        activeMap?.takeUnless { it.disposed }?.let(::resumeMap)
    }

    override fun onPause() {
        resumed = false
        cancelNfcScan()
        activeMap?.pause()
        super.onPause()
    }

    override fun onDestroy() {
        bleController?.dispose()
        bleController = null
        cancelNfcScan()
        activeMap?.dispose()
        activeMap = null
        super.onDestroy()
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == LOCATION_PERMISSION_REQUEST) {
            val result = locationResult
            locationResult = null
            result?.success(null)
        } else if (requestCode == BLE_PERMISSION_REQUEST) {
            val result = blePermissionResult
            blePermissionResult = null
            result?.success(bleController?.status() ?: "unsupported")
        }
    }

    private fun nfcStatus(): String {
        val adapter = nfcAdapter ?: return "unsupported"
        return if (adapter.isEnabled) "ready" else "disabled"
    }

    private fun startNfcScan(result: MethodChannel.Result) {
        val adapter = nfcAdapter
        if (adapter == null) {
            result.error("nfc_unsupported", "此设备不支持 NFC", null)
            return
        }
        if (!adapter.isEnabled) {
            result.error("nfc_disabled", "请先在手机设置中开启 NFC", null)
            return
        }
        cancelNfcScan()
        nfcScanResult = result
        // 必须包含 FLAG_READER_NFC_V（ISO 15693），否则读不到 ST25DV16K（docs/pairing.md §2）。
        val flags = NfcAdapter.FLAG_READER_NFC_V or
            NfcAdapter.FLAG_READER_NFC_A or
            NfcAdapter.FLAG_READER_NFC_B or
            NfcAdapter.FLAG_READER_NFC_F
        try {
            adapter.enableReaderMode(
                this,
                { tag -> handleDiscoveredTag(tag) },
                flags,
                null,
            )
            nfcReaderActive = true
        } catch (e: Exception) {
            nfcScanResult = null
            nfcReaderActive = false
            result.error("nfc_error", "无法启动 NFC 读取", null)
        }
    }

    private fun handleDiscoveredTag(tag: Tag) {
        val uri = readUriFromTag(tag)
        runOnUiThread {
            stopNfcReaderMode()
            val pending = nfcScanResult
            nfcScanResult = null
            pending?.success(uri ?: "")
        }
    }

    private fun stopNfcReaderMode() {
        if (!nfcReaderActive) return
        nfcReaderActive = false
        try {
            nfcAdapter?.disableReaderMode(this)
        } catch (_: Exception) {
        }
    }

    private fun cancelNfcScan() {
        stopNfcReaderMode()
        val pending = nfcScanResult
        nfcScanResult = null
        pending?.success(null)
    }

    private fun extractBindUri(intent: Intent?): String? {
        if (intent == null) return null
        val action = intent.action ?: return null
        if (action == NfcAdapter.ACTION_NDEF_DISCOVERED ||
            action == NfcAdapter.ACTION_TECH_DISCOVERED ||
            action == NfcAdapter.ACTION_TAG_DISCOVERED
        ) {
            val rawMsgs = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                intent.getParcelableArrayExtra(
                    NfcAdapter.EXTRA_NDEF_MESSAGES,
                    NdefMessage::class.java,
                )
            } else {
                @Suppress("DEPRECATION")
                intent.getParcelableArrayExtra(NfcAdapter.EXTRA_NDEF_MESSAGES)
            }
            if (rawMsgs != null) {
                for (item in rawMsgs) {
                    val msg = item as? NdefMessage ?: continue
                    val uri = extractUriFromMessage(msg)
                    if (uri != null && isBindUri(uri)) return uri
                }
            }
            val tag = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                intent.getParcelableExtra(NfcAdapter.EXTRA_TAG, Tag::class.java)
            } else {
                @Suppress("DEPRECATION")
                intent.getParcelableExtra(NfcAdapter.EXTRA_TAG)
            }
            if (tag != null) {
                val uri = readUriFromTag(tag)
                if (uri != null && isBindUri(uri)) return uri
            }
        }
        val dataUri = intent.data?.toString()
        if (dataUri != null && isBindUri(dataUri)) {
            return dataUri
        }
        return null
    }

    private fun isBindUri(raw: String): Boolean {
        val parsed = Uri.parse(raw)
        return parsed.path == "/bind" &&
            !parsed.getQueryParameter("d").isNullOrBlank() &&
            !parsed.getQueryParameter("c").isNullOrBlank()
    }

    private fun readUriFromTag(tag: Tag): String? {
        // 1. 优先走系统 Ndef 接口（支持 Type 1-5，含 ST25DV16K）。
        val ndef = Ndef.get(tag)
        if (ndef != null) {
            try {
                ndef.cachedNdefMessage?.let { msg ->
                    extractUriFromMessage(msg)?.let { return it }
                }
                ndef.connect()
                val msg = ndef.ndefMessage
                if (msg != null) {
                    extractUriFromMessage(msg)?.let { return it }
                }
            } catch (_: Exception) {
            } finally {
                try {
                    ndef.close()
                } catch (_: Exception) {
                }
            }
        }
        // 2. 兜底直接按 ISO 15693 (NfcV) 逐块读出 Type 5 CC + NDEF TLV。
        return readType5UriViaNfcV(tag)
    }

    private fun readType5UriViaNfcV(tag: Tag): String? {
        val nfcv = NfcV.get(tag) ?: return null
        return try {
            nfcv.connect()
            val raw = ByteArrayOutputStream()
            for (block in 0 until TYPE5_MAX_BLOCKS) {
                val resp = readSingleBlock(nfcv, tag.id, block) ?: break
                if (resp.size < 2 || resp[0].toInt() != 0x00) break
                raw.write(resp, 1, resp.size - 1)
                val bytes = raw.toByteArray()
                if (block == 0 && bytes.isNotEmpty() &&
                    bytes[0] != 0xE1.toByte() && bytes[0] != 0xE2.toByte()
                ) {
                    return null
                }
                if (bytes.size >= 8 && hasCompleteNdefTlv(bytes)) {
                    break
                }
            }
            parseType5NdefUri(raw.toByteArray())
        } catch (_: Exception) {
            null
        } finally {
            try {
                nfcv.close()
            } catch (_: Exception) {
            }
        }
    }

    private fun readSingleBlock(nfcv: NfcV, uid: ByteArray?, block: Int): ByteArray? {
        val nonAddressed = byteArrayOf(0x02, 0x20, block.toByte())
        try {
            val resp = nfcv.transceive(nonAddressed)
            if (resp != null && resp.isNotEmpty() && resp[0].toInt() == 0x00) {
                return resp
            }
        } catch (_: Exception) {
        }
        if (uid != null && uid.size == 8) {
            val addressed = ByteArray(11)
            addressed[0] = 0x22
            addressed[1] = 0x20
            System.arraycopy(uid, 0, addressed, 2, 8)
            addressed[10] = block.toByte()
            return try {
                nfcv.transceive(addressed)
            } catch (_: Exception) {
                null
            }
        }
        return null
    }

    private fun hasCompleteNdefTlv(bytes: ByteArray): Boolean {
        val ccLen = when (bytes[0]) {
            0xE1.toByte() -> 4
            0xE2.toByte() -> 8
            else -> return true
        }
        var pos = ccLen
        while (pos < bytes.size && bytes[pos].toInt() == 0x00) pos++
        if (pos >= bytes.size) return false
        if (bytes[pos] == 0xFE.toByte()) return true
        if (bytes[pos] != 0x03.toByte()) return true
        pos++
        if (pos >= bytes.size) return false
        var tlvLen = bytes[pos++].toInt() and 0xFF
        if (tlvLen == 0xFF) {
            if (pos + 2 > bytes.size) return false
            tlvLen = ((bytes[pos].toInt() and 0xFF) shl 8) or (bytes[pos + 1].toInt() and 0xFF)
            pos += 2
        }
        return bytes.size >= pos + tlvLen
    }

    private fun parseType5NdefUri(bytes: ByteArray): String? {
        if (bytes.size < 8) return null
        val ccLen = when (bytes[0]) {
            0xE1.toByte() -> 4
            0xE2.toByte() -> 8
            else -> return null
        }
        var pos = ccLen
        while (pos < bytes.size && bytes[pos].toInt() == 0x00) pos++
        if (pos + 2 > bytes.size || bytes[pos] != 0x03.toByte()) return null
        pos++
        var tlvLen = bytes[pos++].toInt() and 0xFF
        if (tlvLen == 0xFF) {
            if (pos + 2 > bytes.size) return null
            tlvLen = ((bytes[pos].toInt() and 0xFF) shl 8) or (bytes[pos + 1].toInt() and 0xFF)
            pos += 2
        }
        if (tlvLen <= 0 || pos + tlvLen > bytes.size) return null
        val ndefBytes = bytes.copyOfRange(pos, pos + tlvLen)
        return try {
            extractUriFromMessage(NdefMessage(ndefBytes))
        } catch (_: Exception) {
            null
        }
    }

    private fun extractUriFromMessage(msg: NdefMessage): String? {
        for (record in msg.records) {
            record.toUri()?.toString()?.let { return it }
            if (record.tnf == NdefRecord.TNF_WELL_KNOWN &&
                record.type.contentEquals(NdefRecord.RTD_URI) &&
                record.payload.isNotEmpty()
            ) {
                val code = record.payload[0].toInt() and 0xFF
                val prefix = URI_PREFIXES.getOrElse(code) { "" }
                val body = String(
                    record.payload,
                    1,
                    record.payload.size - 1,
                    StandardCharsets.UTF_8,
                )
                return prefix + body
            }
            if (record.tnf == NdefRecord.TNF_ABSOLUTE_URI && record.payload.isNotEmpty()) {
                return String(record.payload, StandardCharsets.UTF_8)
            }
        }
        return null
    }

    private fun mapStatus(): String = when {
        !hasMapKey -> "unavailable"
        !mapPreferences.getBoolean("privacy_agreed", false) -> "consent"
        !hasLocationPermission() -> "location"
        else -> "ready"
    }

    private fun onMapDisposed(view: AmapPlatformView) {
        if (activeMap === view) activeMap = null
    }

    private fun resumeMap(view: AmapPlatformView) {
        view.resume()
        view.setLocationEnabled(hasLocationPermission())
    }

    private fun requestMapLocation(result: MethodChannel.Result) {
        when {
            mapStatus() == "ready" -> result.success(null)
            mapStatus() != "location" -> result.error("consent_required", "请先同意隐私说明", null)
            locationResult != null -> result.error("request_pending", "定位授权正在处理", null)
            else -> {
                locationResult = result
                requestPermissions(
                    arrayOf(Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION),
                    LOCATION_PERMISSION_REQUEST,
                )
            }
        }
    }

    private fun hasLocationPermission(): Boolean =
        checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED ||
            checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED

    private fun requestBlePermission(result: MethodChannel.Result) {
        val ble = bleController
        if (ble == null) {
            result.success("unsupported")
            return
        }
        if (ble.hasPermissions()) {
            result.success(ble.status())
            return
        }
        if (blePermissionResult != null) {
            result.error("request_pending", "蓝牙授权正在处理", null)
            return
        }
        blePermissionResult = result
        requestPermissions(ble.requiredPermissions(), BLE_PERMISSION_REQUEST)
    }

    private companion object {
        const val LOCATION_PERMISSION_REQUEST = 4102
        const val BLE_PERMISSION_REQUEST = 4103
        const val TYPE5_MAX_BLOCKS = 32
        val URI_PREFIXES = arrayOf(
            "",
            "http://www.",
            "https://www.",
            "http://",
            "https://",
        )
    }
}
