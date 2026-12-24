package top.byciclelocating.app

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.location.LocationManager
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import com.amap.api.maps.AMapOptions
import com.amap.api.maps.CameraUpdateFactory
import com.amap.api.maps.CoordinateConverter
import com.amap.api.maps.TextureMapView
import com.amap.api.maps.model.BitmapDescriptor
import com.amap.api.maps.model.BitmapDescriptorFactory
import com.amap.api.maps.model.LatLng
import com.amap.api.maps.model.Marker
import com.amap.api.maps.model.MarkerOptions
import com.amap.api.maps.model.MyLocationStyle
import com.amap.api.maps.model.Polyline
import com.amap.api.maps.model.PolylineOptions
import io.flutter.plugin.common.BinaryMessenger
import io.flutter.plugin.common.MethodChannel
import io.flutter.plugin.platform.PlatformView
import kotlin.math.roundToInt

internal class AmapPlatformView(
    context: Context,
    viewId: Int,
    messenger: BinaryMessenger,
    private val onDisposed: (AmapPlatformView) -> Unit,
) : PlatformView {
    private val mapView = TextureMapView(context).apply { onCreate(null) }
    private val map = mapView.map
    private val density = context.resources.displayMetrics.density
    private val locationManager = context.getSystemService(LocationManager::class.java)
    private val channel = MethodChannel(messenger, "bkl/amap-view/$viewId")
    private val converter = CoordinateConverter(context.applicationContext)
        .from(CoordinateConverter.CoordType.GPS)
    private val vehicleIcon by lazy { mapIcon(R.drawable.map_marker_vehicle) }
    private var marker: Marker? = null
    private var polyline: Polyline? = null
    private var location: LatLng? = null
    private var track = emptyList<LatLng>()
    private var deviceId: String? = null
    private var phonePoint: LatLng? = null
    private var cameraCenterY: Double? = null
    private var focusVehicle = false
    private var focusPending = true
    private var awaitingPrecisePhoneFocus = false
    private var phoneFocusDeadline: Long? = null
    private val retryPhoneFocus = Runnable { focusIfReady() }
    private var animateFocus = false
    private var locationEnabled = false
    private var mapReady = false
    private var resumed = false
    var disposed = false
        private set

    init {
        map.uiSettings.apply {
            isZoomControlsEnabled = false
            isZoomGesturesEnabled = true
            isScrollGesturesEnabled = true
            logoPosition = AMapOptions.LOGO_POSITION_BOTTOM_LEFT
            setLogoLeftMargin((12 * density).roundToInt())
        }
        mapView.addOnLayoutChangeListener { _, left, top, right, bottom, _, _, _, _ ->
            if (right > left && bottom > top) {
                map.uiSettings.setLogoBottomMargin(
                    (bottom - top - (56 * density).roundToInt()).coerceAtLeast(0),
                )
            }
        }
        // 蓝点持续更新，相机只在切换焦点或补正首次定位时移动。
        map.myLocationStyle = MyLocationStyle()
            .myLocationIcon(mapIcon(R.drawable.map_marker_phone))
            .anchor(0.5f, 0.5f)
            .myLocationType(MyLocationStyle.LOCATION_TYPE_LOCATION_ROTATE_NO_CENTER)
            .interval(4000)
        map.setOnMyLocationChangeListener { phoneLocation ->
            if (phoneLocation != null) {
                val point = LatLng(phoneLocation.latitude, phoneLocation.longitude)
                mapView.post {
                    if (!disposed && resumed && locationEnabled) {
                        phonePoint = point
                        focusIfReady()
                    }
                }
            }
        }
        map.setOnMapLoadedListener {
            mapView.post {
                if (!disposed) {
                    mapReady = true
                    focusIfReady()
                }
            }
        }
        map.setOnMapTouchListener { event ->
            if (event.actionMasked == MotionEvent.ACTION_DOWN && !focusVehicle &&
                (focusPending || awaitingPrecisePhoneFocus)
            ) {
                focusPending = false
                awaitingPrecisePhoneFocus = false
                clearPhoneFocusDeadline()
            }
        }
        channel.setMethodCallHandler { call, result ->
            if (call.method == "update") {
                val arguments = call.arguments as? Map<*, *>
                if (arguments == null) {
                    result.error("invalid_update", "地图更新参数无效", null)
                } else {
                    update(arguments)
                    result.success(null)
                }
            } else {
                result.notImplemented()
            }
        }
    }

    override fun getView(): View = mapView

    fun resume() {
        if (disposed || resumed) return
        resumed = true
        mapView.onResume()
    }

    fun pause() {
        if (disposed || !resumed) return
        resumed = false
        awaitingPrecisePhoneFocus = false
        clearPhoneFocusDeadline()
        setLocationEnabled(false)
        mapView.onPause()
    }

    fun setLocationEnabled(enabled: Boolean) {
        if (disposed) return
        if (locationEnabled != enabled) {
            locationEnabled = enabled
            map.isMyLocationEnabled = enabled
        }
        focusIfReady()
    }

    override fun dispose() {
        if (disposed) return
        pause()
        disposed = true
        channel.setMethodCallHandler(null)
        map.setOnMyLocationChangeListener(null)
        map.setOnMapLoadedListener(null)
        map.setOnMapTouchListener(null)
        mapView.onDestroy()
        onDisposed(this)
    }

    private fun update(arguments: Map<*, *>) {
        cameraCenterY = (arguments["cameraCenterY"] as? Number)?.toDouble()
        val nextFocus = arguments["focusVehicle"] == true
        val nextDeviceId = arguments["deviceId"] as? String
        if (nextFocus != focusVehicle || (nextFocus && nextDeviceId != deviceId)) {
            map.stopAnimation()
            awaitingPrecisePhoneFocus = false
            clearPhoneFocusDeadline()
            focusPending = true
            animateFocus = arguments["animate"] == true
        }
        focusVehicle = nextFocus
        deviceId = nextDeviceId
        updateOverlays(
            wgsPoint(arguments["location"]),
            (arguments["track"] as? List<*>)?.mapNotNull(::wgsPoint).orEmpty(),
        )
        focusIfReady()
    }

    private fun applyCameraCenter() {
        val centerY = cameraCenterY ?: return
        val width = mapView.width
        val height = mapView.height
        if (disposed || width <= 0 || height <= 0) return
        map.setPointToCenter(width / 2, (centerY * density).roundToInt().coerceIn(0, height - 1))
    }

    private fun updateOverlays(nextLocation: LatLng?, nextTrack: List<LatLng>) {
        if (nextLocation != location) {
            location = nextLocation
            if (nextLocation == null) {
                marker?.remove()
                marker = null
            } else {
                val position = toMapPoint(nextLocation)
                val existing = marker
                if (existing == null) {
                    marker = map.addMarker(
                        MarkerOptions().position(position).icon(vehicleIcon).anchor(0.5f, 0.5f),
                    )
                } else {
                    existing.position = position
                }
            }
        }
        if (nextTrack != track) {
            track = nextTrack
            if (nextTrack.size < 2) {
                polyline?.remove()
                polyline = null
            } else {
                val points = nextTrack.map(::toMapPoint)
                val existing = polyline
                if (existing == null) {
                    polyline = map.addPolyline(
                        PolylineOptions().addAll(points).color(Color.rgb(28, 124, 74)).width(4 * density),
                    )
                } else {
                    existing.points = points
                }
            }
        }
    }

    private fun focusIfReady() {
        if (disposed || !resumed || !mapReady) return
        if (!focusPending) {
            if (!awaitingPrecisePhoneFocus || !locationEnabled) return
            val precise = recentGpsPoint() ?: return
            awaitingPrecisePhoneFocus = false
            map.stopAnimation()
            map.moveCamera(CameraUpdateFactory.newLatLng(precise))
            return
        }
        val target = when {
            focusVehicle -> marker?.position
            locationEnabled -> phoneFocusPoint()
            else -> null
        } ?: return
        clearPhoneFocusDeadline()
        focusPending = false
        applyCameraCenter()
        val camera = CameraUpdateFactory.newLatLngZoom(target, map.cameraPosition.zoom.coerceAtLeast(16f))
        if (animateFocus) map.animateCamera(camera, 380, null)
        else map.moveCamera(camera)
    }

    private fun phoneFocusPoint(): LatLng? {
        if (mapView.context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) !=
            PackageManager.PERMISSION_GRANTED
        ) return phonePoint

        recentGpsPoint()?.let { return it }
        val now = SystemClock.elapsedRealtime()
        val deadline = phoneFocusDeadline
        if (deadline != null) {
            if (now < deadline) return null
            val fallback = phonePoint ?: marker?.position ?: return null
            // 超时先给出可用视角，第一笔精确定位到达时补正一次。
            awaitingPrecisePhoneFocus = true
            return fallback
        }

        // 给精确 GPS 两个定位周期，避免先到的网络位置锁住镜头。
        phoneFocusDeadline = now + 8_000
        mapView.postDelayed(retryPhoneFocus, 8_000)
        return null
    }

    private fun clearPhoneFocusDeadline() {
        mapView.removeCallbacks(retryPhoneFocus)
        phoneFocusDeadline = null
    }

    private fun recentGpsPoint(): LatLng? {
        val fix = try {
            locationManager?.getLastKnownLocation(LocationManager.GPS_PROVIDER)
        } catch (_: SecurityException) {
            null
        } ?: return null
        val ageMs = (SystemClock.elapsedRealtimeNanos() - fix.elapsedRealtimeNanos) / 1_000_000
        if (ageMs !in 0L..15_000L || !fix.hasAccuracy()) return null

        return toMapPoint(LatLng(fix.latitude, fix.longitude))
    }

    private fun toMapPoint(point: LatLng): LatLng = converter.coord(point).convert()

    private fun mapIcon(resourceId: Int): BitmapDescriptor {
        val drawable = requireNotNull(mapView.context.getDrawable(resourceId))
        val bitmap = Bitmap.createBitmap(
            drawable.intrinsicWidth,
            drawable.intrinsicHeight,
            Bitmap.Config.ARGB_8888,
        )
        drawable.setBounds(0, 0, bitmap.width, bitmap.height)
        drawable.draw(Canvas(bitmap))
        return BitmapDescriptorFactory.fromBitmap(bitmap)
    }

    private fun wgsPoint(value: Any?): LatLng? {
        val coordinates = value as? List<*> ?: return null
        val latitude = (coordinates.getOrNull(0) as? Number)?.toDouble() ?: return null
        val longitude = (coordinates.getOrNull(1) as? Number)?.toDouble() ?: return null
        if (latitude !in -90.0..90.0 || longitude !in -180.0..180.0) return null
        return LatLng(latitude, longitude)
    }
}
