package top.byciclelocating.app

import android.Manifest
import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.BluetoothLeScanner
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import io.flutter.plugin.common.MethodChannel
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets
import java.util.ArrayDeque
import java.util.UUID
import kotlin.random.Random

/**
 * 原生 Android BLE 近场扫描、GATT 连接、RSSI 采样与 local-cmd 分片发送。
 *
 * 契约见 docs/pairing.md §5–§6：
 * - 只提供近场 RSSI 提示、状态读取与本地找车（find），绝不参与绑定/解绑/授权；
 * - RSSI 滞回与 3 采样去抖在 Dart 侧 BleProximityTracker 统一完成，本类只上送真实采样。
 */
@SuppressLint("MissingPermission")
class BleProximityController(
    private val context: Context,
    private val onStatusEvent: (Map<String, Any?>) -> Unit,
) {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val bluetoothManager =
        context.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager
    private val adapter: BluetoothAdapter?
        get() = bluetoothManager?.adapter

    private var watching = false
    private var targetDeviceId: String? = null
    private var targetAdvName: String? = null

    private var scanning = false
    private var connecting = false
    private var gatt: BluetoothGatt? = null
    private var negotiatedMtu = 23
    private var chrInfo: BluetoothGattCharacteristic? = null
    private var chrStatus: BluetoothGattCharacteristic? = null
    private var chrCmd: BluetoothGattCharacteristic? = null
    private var chrAck: BluetoothGattCharacteristic? = null

    private var lastRssiDbm: Int? = null
    private var lastOnline: Boolean? = null
    private var lastGpsFix: Boolean? = null
    private var lastBatteryPct: Int? = null
    private var deviceVerified = false

    private val cccdQueue = ArrayDeque<BluetoothGattCharacteristic>()
    private val writeQueue = ArrayDeque<ByteArray>()
    private var writingFrame = false

    private var pendingCmdId: String? = null
    private var pendingCmdResult: MethodChannel.Result? = null
    private val cmdTimeoutRunnable = Runnable {
        finishPendingCmd(errorCode = "timeout", errorMsg = "车辆未响应找车指令，请靠近后重试")
    }

    private val statusReasm = FrameReassembler()
    private val ackReasm = FrameReassembler()

    private var mtuFallbackScheduled = false
    private val mtuFallbackRunnable = Runnable {
        mtuFallbackScheduled = false
        gatt?.discoverServices()
    }

    private val rssiPollRunnable = object : Runnable {
        override fun run() {
            val g = gatt ?: return
            if (!watching) return
            g.readRemoteRssi()
            mainHandler.postDelayed(this, RSSI_POLL_INTERVAL_MS)
        }
    }

    private val restartScanRunnable = Runnable {
        if (watching && gatt == null && !connecting) {
            beginScan()
        }
    }

    fun status(): String {
        val bt = adapter ?: return "unsupported"
        if (!context.packageManager.hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE)) {
            return "unsupported"
        }
        if (!hasPermissions()) return "permission"
        if (!bt.isEnabled) return "bluetooth_off"
        return "ready"
    }

    fun hasPermissions(): Boolean {
        return requiredPermissions().all { perm ->
            context.checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED
        }
    }

    fun requiredPermissions(): Array<String> =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            arrayOf(
                Manifest.permission.BLUETOOTH_SCAN,
                Manifest.permission.BLUETOOTH_CONNECT,
            )
        } else {
            arrayOf(Manifest.permission.ACCESS_FINE_LOCATION)
        }

    fun startWatch(deviceId: String) {
        stopWatchInternal()
        watching = true
        targetDeviceId = deviceId
        targetAdvName = if (deviceId.length >= 4) "BKL-${deviceId.takeLast(4)}" else null

        val st = status()
        if (st != "ready") {
            emitState(state = st, connected = false, rssiDbm = null)
            return
        }
        emitState(state = "searching", connected = false, rssiDbm = null)
        beginScan()
    }

    fun stopWatch() {
        stopWatchInternal()
    }

    fun findBike(deviceId: String, durationSeconds: Int, result: MethodChannel.Result) {
        val g = gatt
        val cmdChar = chrCmd
        if (!watching || targetDeviceId != deviceId || g == null || cmdChar == null) {
            result.error("not_connected", "尚未通过蓝牙连接到车辆，请靠近后再试", null)
            return
        }
        if (pendingCmdResult != null) {
            result.error("busy", "上一条找车指令仍在处理中", null)
            return
        }
        val cmdId = buildString {
            repeat(8) { append("0123456789abcdef"[Random.nextInt(16)]) }
        }
        val dur = durationSeconds.coerceIn(1, 60)
        val payload = "{\"op\":\"find\",\"id\":\"$cmdId\",\"params\":{\"dur_s\":$dur}}"
            .toByteArray(StandardCharsets.UTF_8)

        val maxPayload = (negotiatedMtu - 3 - FRAME_HDR_LEN).coerceIn(18, FRAME_MAX_PAYLOAD)
        writeQueue.clear()
        var seq = 0
        var offset = 0
        while (offset < payload.size) {
            val chunk = minOf(maxPayload, payload.size - offset)
            val isLast = (offset + chunk) >= payload.size
            val frame = ByteArray(FRAME_HDR_LEN + chunk)
            frame[0] = (seq and 0xFF).toByte()
            frame[1] = if (isLast) FRAME_FLAG_LAST else 0
            System.arraycopy(payload, offset, frame, FRAME_HDR_LEN, chunk)
            writeQueue.addLast(frame)
            offset += chunk
            seq++
        }

        pendingCmdId = cmdId
        pendingCmdResult = result
        mainHandler.removeCallbacks(cmdTimeoutRunnable)
        mainHandler.postDelayed(cmdTimeoutRunnable, CMD_TIMEOUT_MS)
        drainWriteQueue()
    }

    fun dispose() {
        stopWatchInternal()
    }

    private fun stopWatchInternal() {
        watching = false
        mainHandler.removeCallbacks(rssiPollRunnable)
        mainHandler.removeCallbacks(restartScanRunnable)
        mainHandler.removeCallbacks(mtuFallbackRunnable)
        mainHandler.removeCallbacks(cmdTimeoutRunnable)
        mtuFallbackScheduled = false
        stopScan()
        closeGatt()
        finishPendingCmd(errorCode = "cancelled", errorMsg = "蓝牙连接已关闭")
        lastRssiDbm = null
        lastOnline = null
        lastGpsFix = null
        lastBatteryPct = null
        deviceVerified = false
    }

    private fun beginScan() {
        val st = status()
        if (st != "ready") {
            emitState(state = st, connected = false, rssiDbm = null)
            return
        }
        val scanner: BluetoothLeScanner = adapter?.bluetoothLeScanner ?: run {
            emitState(state = "bluetooth_off", connected = false, rssiDbm = null)
            return
        }
        if (scanning) return

        val filter = ScanFilter.Builder()
            .setServiceUuid(ParcelUuid(SVC_UUID))
            .build()
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
            .build()
        try {
            scanner.startScan(listOf(filter), settings, scanCallback)
            scanning = true
        } catch (_: Exception) {
            scanning = false
            emitState(state = "bluetooth_off", connected = false, rssiDbm = null)
        }
    }

    private fun stopScan() {
        if (!scanning) return
        scanning = false
        try {
            adapter?.bluetoothLeScanner?.stopScan(scanCallback)
        } catch (_: Exception) {
        }
    }

    private fun closeGatt() {
        connecting = false
        val g = gatt
        gatt = null
        chrInfo = null
        chrStatus = null
        chrCmd = null
        chrAck = null
        cccdQueue.clear()
        writeQueue.clear()
        writingFrame = false
        negotiatedMtu = 23
        statusReasm.reset()
        ackReasm.reset()
        try {
            g?.disconnect()
            g?.close()
        } catch (_: Exception) {
        }
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            if (!watching) return
            val name = result.scanRecord?.deviceName ?: result.device.name
            val expected = targetAdvName
            if (expected != null && !name.isNullOrEmpty() && name != expected) {
                return
            }
            lastRssiDbm = result.rssi
            emitState(state = "searching", connected = false, rssiDbm = result.rssi)

            if (!connecting && gatt == null) {
                connecting = true
                stopScan()
                mainHandler.post {
                    if (!watching) return@post
                    gatt = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                        result.device.connectGatt(
                            context,
                            false,
                            gattCallback,
                            BluetoothDevice.TRANSPORT_LE,
                        )
                    } else {
                        result.device.connectGatt(context, false, gattCallback)
                    }
                }
            }
        }

        override fun onScanFailed(errorCode: Int) {
            scanning = false
            if (watching) {
                mainHandler.postDelayed(restartScanRunnable, 2000)
            }
        }
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            mainHandler.post {
                if (g !== gatt) {
                    try {
                        g.close()
                    } catch (_: Exception) {
                    }
                    return@post
                }
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    connecting = false
                    deviceVerified = false
                    // 等 GATT 服务发现与通知订阅完成后再对外标记已连接，避免按钮刚亮起时写入失败。
                    emitState(state = "searching", connected = false, rssiDbm = lastRssiDbm)
                    val mtuRequested = g.requestMtu(517)
                    if (mtuRequested) {
                        mtuFallbackScheduled = true
                        mainHandler.postDelayed(mtuFallbackRunnable, 2500)
                    } else {
                        g.discoverServices()
                    }
                } else {
                    mainHandler.removeCallbacks(rssiPollRunnable)
                    mainHandler.removeCallbacks(mtuFallbackRunnable)
                    mtuFallbackScheduled = false
                    finishPendingCmd(errorCode = "disconnected", errorMsg = "蓝牙连接已断开，请靠近后重试")
                    closeGatt()
                    if (watching) {
                        val st = status()
                        emitState(
                            state = if (st == "ready") "searching" else st,
                            connected = false,
                            rssiDbm = null,
                        )
                        if (st == "ready") {
                            mainHandler.postDelayed(restartScanRunnable, 1500)
                        }
                    }
                }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            mainHandler.post {
                if (g !== gatt) return@post
                if (mtuFallbackScheduled) {
                    mainHandler.removeCallbacks(mtuFallbackRunnable)
                    mtuFallbackScheduled = false
                }
                if (status == BluetoothGatt.GATT_SUCCESS && mtu >= 23) {
                    negotiatedMtu = mtu
                }
                g.discoverServices()
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            mainHandler.post {
                if (g !== gatt) return@post
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    g.disconnect()
                    return@post
                }
                val svc = g.getService(SVC_UUID)
                if (svc == null) {
                    g.disconnect()
                    return@post
                }
                chrInfo = svc.getCharacteristic(CHR_INFO_UUID)
                chrStatus = svc.getCharacteristic(CHR_STATUS_UUID)
                chrCmd = svc.getCharacteristic(CHR_CMD_UUID)
                chrAck = svc.getCharacteristic(CHR_ACK_UUID)

                val info = chrInfo
                if (info != null) {
                    g.readCharacteristic(info)
                } else {
                    subscribeCharacteristics(g)
                }
            }
        }

        @Deprecated("Deprecated in API 33")
        override fun onCharacteristicRead(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int,
        ) {
            @Suppress("DEPRECATION")
            val bytes = characteristic.value ?: ByteArray(0)
            handleCharacteristicRead(g, characteristic, bytes, status)
        }

        override fun onCharacteristicRead(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray,
            status: Int,
        ) {
            handleCharacteristicRead(g, characteristic, value, status)
        }

        override fun onDescriptorWrite(
            g: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int,
        ) {
            mainHandler.post {
                if (g !== gatt) return@post
                drainCccdQueue(g)
            }
        }

        override fun onCharacteristicWrite(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int,
        ) {
            mainHandler.post {
                if (g !== gatt) return@post
                writingFrame = false
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    writeQueue.clear()
                    finishPendingCmd(errorCode = "write_failed", errorMsg = "蓝牙发送找车指令失败")
                    return@post
                }
                drainWriteQueue()
            }
        }

        @Deprecated("Deprecated in API 33")
        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
        ) {
            @Suppress("DEPRECATION")
            val bytes = characteristic.value ?: ByteArray(0)
            handleCharacteristicChanged(g, characteristic, bytes)
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray,
        ) {
            handleCharacteristicChanged(g, characteristic, value)
        }

        override fun onReadRemoteRssi(g: BluetoothGatt, rssi: Int, status: Int) {
            mainHandler.post {
                if (g !== gatt || !watching) return@post
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    lastRssiDbm = rssi
                    emitState(state = "connected", connected = true, rssiDbm = rssi)
                }
            }
        }
    }

    private fun handleCharacteristicRead(
        g: BluetoothGatt,
        characteristic: BluetoothGattCharacteristic,
        bytes: ByteArray,
        status: Int,
    ) {
        mainHandler.post {
            if (g !== gatt) return@post
            if (status == BluetoothGatt.GATT_SUCCESS && characteristic.uuid == CHR_INFO_UUID) {
                val jsonText = String(bytes, StandardCharsets.UTF_8)
                val infoId = parseInfoJson(jsonText)
                if (infoId != null && targetDeviceId != null && infoId != targetDeviceId) {
                    g.disconnect()
                    return@post
                }
                deviceVerified = true
            }
            subscribeCharacteristics(g)
        }
    }

    private fun subscribeCharacteristics(g: BluetoothGatt) {
        cccdQueue.clear()
        chrStatus?.let { cccdQueue.addLast(it) }
        chrAck?.let { cccdQueue.addLast(it) }
        drainCccdQueue(g)
    }

    private fun drainCccdQueue(g: BluetoothGatt) {
        val next = cccdQueue.pollFirst()
        if (next == null) {
            emitState(state = "connected", connected = true, rssiDbm = lastRssiDbm)
            mainHandler.removeCallbacks(rssiPollRunnable)
            mainHandler.post(rssiPollRunnable)
            return
        }
        g.setCharacteristicNotification(next, true)
        val cccd = next.getDescriptor(CCCD_UUID)
        if (cccd == null) {
            drainCccdQueue(g)
            return
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
        } else {
            @Suppress("DEPRECATION")
            cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
            @Suppress("DEPRECATION")
            g.writeDescriptor(cccd)
        }
    }

    private fun drainWriteQueue() {
        val g = gatt ?: return
        val cmdChar = chrCmd ?: return
        if (writingFrame) return
        val next = writeQueue.pollFirst() ?: return
        writingFrame = true
        val ok = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeCharacteristic(
                cmdChar,
                next,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT,
            ) == android.bluetooth.BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            cmdChar.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
            @Suppress("DEPRECATION")
            cmdChar.value = next
            @Suppress("DEPRECATION")
            g.writeCharacteristic(cmdChar)
        }
        if (!ok) {
            writingFrame = false
            writeQueue.clear()
            finishPendingCmd(errorCode = "write_failed", errorMsg = "蓝牙写入找车指令失败")
        }
    }

    private fun handleCharacteristicChanged(
        g: BluetoothGatt,
        characteristic: BluetoothGattCharacteristic,
        bytes: ByteArray,
    ) {
        mainHandler.post {
            if (g !== gatt) return@post
            when (characteristic.uuid) {
                CHR_STATUS_UUID -> {
                    val jsonText = statusReasm.feedOrRawJson(bytes) ?: return@post
                    parseInfoJson(jsonText)
                    emitState(state = "connected", connected = true, rssiDbm = lastRssiDbm)
                }
                CHR_ACK_UUID -> {
                    val jsonText = ackReasm.feedOrRawJson(bytes) ?: return@post
                    handleAckJson(jsonText)
                }
            }
        }
    }

    private fun parseInfoJson(jsonText: String): String? {
        return try {
            val obj = JSONObject(jsonText)
            if (obj.has("online")) lastOnline = obj.optBoolean("online")
            if (obj.has("gpsFix")) lastGpsFix = obj.optBoolean("gpsFix")
            val battery = obj.optJSONObject("battery")
            if (battery != null && battery.has("pct")) {
                lastBatteryPct = battery.optInt("pct")
            }
            obj.optString("id").takeIf { it.isNotBlank() }
        } catch (_: Exception) {
            null
        }
    }

    private fun handleAckJson(jsonText: String) {
        val expectedId = pendingCmdId ?: return
        try {
            val obj = JSONObject(jsonText)
            val id = obj.optString("id")
            if (id.isNotEmpty() && id != expectedId) return
            val ok = obj.optBoolean("ok", false)
            if (ok) {
                finishPendingCmd(errorCode = null, errorMsg = null)
            } else {
                val err = obj.optString("error", "internal")
                val msg = when (err) {
                    "busy" -> "车辆正在播放提示音，请稍候"
                    "not_supported" -> "当前设备暂不支持此指令"
                    else -> "车辆执行找车失败"
                }
                finishPendingCmd(errorCode = err, errorMsg = msg)
            }
        } catch (_: Exception) {
        }
    }

    private fun finishPendingCmd(errorCode: String?, errorMsg: String?) {
        mainHandler.removeCallbacks(cmdTimeoutRunnable)
        val res = pendingCmdResult
        pendingCmdResult = null
        pendingCmdId = null
        if (res == null) return
        if (errorCode == null) {
            res.success(null)
        } else {
            res.error(errorCode, errorMsg ?: "找车指令失败", null)
        }
    }

    private fun emitState(state: String, connected: Boolean, rssiDbm: Int?) {
        val id = targetDeviceId ?: return
        val payload = mapOf(
            "deviceId" to id,
            "state" to state,
            "connected" to connected,
            "rssiDbm" to rssiDbm,
            "online" to lastOnline,
            "gpsFix" to lastGpsFix,
            "batteryPercent" to lastBatteryPct,
        )
        mainHandler.post { onStatusEvent(payload) }
    }

    private class FrameReassembler {
        private val out = ByteArrayOutputStream()
        private var nextSeq = 0
        private var active = false

        fun reset() {
            out.reset()
            nextSeq = 0
            active = false
        }

        fun feedOrRawJson(bytes: ByteArray): String? {
            if (bytes.isEmpty()) return null
            if (bytes[0] == '{'.code.toByte()) {
                reset()
                return String(bytes, StandardCharsets.UTF_8)
            }
            if (bytes.size < FRAME_HDR_LEN) return null
            val seq = bytes[0].toInt() and 0xFF
            val flags = bytes[1].toInt() and 0xFF
            if (seq == 0) {
                out.reset()
                nextSeq = 0
                active = true
            } else if (!active || seq != nextSeq) {
                reset()
                return null
            }
            out.write(bytes, FRAME_HDR_LEN, bytes.size - FRAME_HDR_LEN)
            nextSeq = (seq + 1) and 0xFF
            if ((flags and FRAME_FLAG_LAST.toInt()) != 0) {
                val res = out.toString(StandardCharsets.UTF_8.name())
                reset()
                return res
            }
            return null
        }
    }

    private companion object {
        val SVC_UUID: UUID = UUID.fromString("6f0b0001-1e5a-4f6b-9c3d-1a2b3c4d5e6f")
        val CHR_INFO_UUID: UUID = UUID.fromString("6f0b0002-1e5a-4f6b-9c3d-1a2b3c4d5e6f")
        val CHR_STATUS_UUID: UUID = UUID.fromString("6f0b0003-1e5a-4f6b-9c3d-1a2b3c4d5e6f")
        val CHR_CMD_UUID: UUID = UUID.fromString("6f0b0004-1e5a-4f6b-9c3d-1a2b3c4d5e6f")
        val CHR_ACK_UUID: UUID = UUID.fromString("6f0b0005-1e5a-4f6b-9c3d-1a2b3c4d5e6f")
        val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        const val FRAME_HDR_LEN = 2
        const val FRAME_FLAG_LAST: Byte = 0x01
        const val FRAME_MAX_PAYLOAD = 180
        const val RSSI_POLL_INTERVAL_MS = 650L
        const val CMD_TIMEOUT_MS = 5000L
    }
}
