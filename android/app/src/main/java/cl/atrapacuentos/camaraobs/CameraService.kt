package cl.atrapacuentos.camaraobs

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.PowerManager
import android.util.Range
import android.view.Surface
import org.json.JSONArray
import org.json.JSONObject
import java.nio.ByteBuffer

/**
 * Servicio en primer plano: servidor TCP + cámara + codificador por hardware.
 * OBS (plugin) controla todo mediante comandos JSON.
 */
class CameraService : Service() {
    companion object {
        const val PORT = 5555
        const val ACTION_STATUS = "cl.atrapacuentos.camaraobs.STATUS"
        @Volatile var running = false
    }

    private lateinit var cm: CameraManager
    private lateinit var server: StreamServer
    private lateinit var dnd: DndController
    private val camThread = HandlerThread("cam").apply { start() }
    private val camHandler = Handler(camThread.looper)
    private var wakeLock: PowerManager.WakeLock? = null

    private var device: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var builder: CaptureRequest.Builder? = null
    private var encoder: MediaCodec? = null
    private var drainThread: Thread? = null
    @Volatile private var streaming = false
    @Volatile private var lastConfig: ByteArray? = null
    private var activeCharacteristics: CameraCharacteristics? = null

    // Controles en vivo
    private var zoom = 1.0f
    private var torch = false
    private var exposureComp = 0
    private var autoFocus = true
    private var focusDistance = 0f

    override fun onCreate() {
        super.onCreate()
        running = true
        cm = getSystemService(Context.CAMERA_SERVICE) as CameraManager
        dnd = DndController(this)
        startAsForeground()
        wakeLock = (getSystemService(Context.POWER_SERVICE) as PowerManager)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "camaraobs:stream").apply { acquire() }
        server = StreamServer(PORT, { cmd -> camHandler.post { onCommand(cmd) } }, { c -> camHandler.post { onClient(c) } })
        server.start()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int) = START_NOT_STICKY
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        stopStreaming()
        dnd.restore()
        server.stop()
        camThread.quitSafely()
        wakeLock?.let { if (it.isHeld) it.release() }
        running = false
        super.onDestroy()
    }

    private fun startAsForeground() {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel("stream", "Transmisión", NotificationManager.IMPORTANCE_LOW))
        val n = Notification.Builder(this, "stream")
            .setContentTitle("Cámara OBS activa")
            .setContentText("Esperando a OBS en el puerto $PORT")
            .setSmallIcon(android.R.drawable.ic_menu_camera)
            .setOngoing(true)
            .build()
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA)
        } else {
            startForeground(1, n)
        }
    }

    // ---------------- Cliente / comandos ----------------

    private fun onClient(connected: Boolean) {
        if (connected) {
            server.sendJson(StreamServer.T_INFO, buildInfo())
            if (streaming) {
                lastConfig?.let { server.send(StreamServer.T_VIDEO, StreamServer.F_CONFIG, it) }
                requestKeyFrame()
            }
        } else {
            stopStreaming()
            dnd.restore()
        }
    }

    private fun onCommand(cmd: JSONObject) {
        when (cmd.optString("cmd")) {
            "info" -> server.sendJson(StreamServer.T_INFO, buildInfo())
            "start" -> startStreaming(cmd)
            "stop" -> stopStreaming()
            "dnd" -> {
                val ok = if (cmd.optBoolean("on", true)) dnd.enable() else { dnd.restore(); true }
                event("dnd", JSONObject().put("ok", ok).put("granted", dnd.granted()))
            }
            "set" -> {
                if (cmd.has("zoom")) zoom = cmd.getDouble("zoom").toFloat()
                if (cmd.has("torch")) torch = cmd.getBoolean("torch")
                if (cmd.has("exposureComp")) exposureComp = cmd.getInt("exposureComp")
                if (cmd.has("autoFocus")) autoFocus = cmd.getBoolean("autoFocus")
                if (cmd.has("focusDistance")) focusDistance = cmd.getDouble("focusDistance").toFloat()
                applyControls()
            }
        }
    }

    private fun event(name: String, extra: JSONObject = JSONObject()) {
        extra.put("event", name)
        server.sendJson(StreamServer.T_INFO, extra)
    }

    // ---------------- Info de cámaras ----------------

    private fun buildInfo(): JSONObject {
        val cams = JSONArray()
        for (id in cm.cameraIdList) {
            val ch = cm.getCameraCharacteristics(id)
            val map = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: continue
            val sizes = JSONArray()
            for (s in map.getOutputSizes(MediaCodec::class.java) ?: emptyArray()) {
                val dur = map.getOutputMinFrameDuration(MediaCodec::class.java, s)
                val fps = if (dur > 0) (1_000_000_000.0 / dur).toInt() else 30
                sizes.put(JSONObject().put("w", s.width).put("h", s.height).put("fps", fps))
            }
            val facing = when (ch.get(CameraCharacteristics.LENS_FACING)) {
                CameraCharacteristics.LENS_FACING_BACK -> "back"
                CameraCharacteristics.LENS_FACING_FRONT -> "front"
                else -> "external"
            }
            val maxZoom = if (Build.VERSION.SDK_INT >= 30)
                ch.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE)?.upper?.toDouble() ?: 1.0
            else ch.get(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM)?.toDouble() ?: 1.0
            val pixelArray = ch.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE)
            cams.put(
                JSONObject().put("id", id).put("facing", facing).put("sizes", sizes)
                    .put("maxZoom", maxZoom)
                    .put("sensorW", pixelArray?.width ?: 0).put("sensorH", pixelArray?.height ?: 0)
            )
        }
        return JSONObject().put("event", "info").put("model", Build.MODEL)
            .put("cameras", cams).put("dndGranted", dnd.granted())
            .put("codecs", JSONArray().put("hevc").put("h264"))
    }

    private fun defaultCameraId(): String =
        cm.cameraIdList.firstOrNull {
            cm.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK
        } ?: cm.cameraIdList.first()

    // ---------------- Transmisión ----------------

    @SuppressLint("MissingPermission")
    private fun startStreaming(cfg: JSONObject) {
        stopStreaming()
        try {
            val id = cfg.optString("camera", "").ifEmpty { defaultCameraId() }
            val w = cfg.optInt("width", 1920)
            val h = cfg.optInt("height", 1080)
            val fps = cfg.optInt("fps", 30)
            val bitrate = cfg.optInt("bitrate", 20_000_000)
            var mime = if (cfg.optString("codec", "hevc") == "h264") MediaFormat.MIMETYPE_VIDEO_AVC else MediaFormat.MIMETYPE_VIDEO_HEVC

            fun makeFormat(m: String) = MediaFormat.createVideoFormat(m, w, h).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
                setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR)
            }

            var enc: MediaCodec
            try {
                enc = MediaCodec.createEncoderByType(mime)
                enc.configure(makeFormat(mime), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            } catch (e: Exception) {
                if (mime != MediaFormat.MIMETYPE_VIDEO_AVC) {
                    // HEVC no disponible a esa resolución: se intenta H.264
                    mime = MediaFormat.MIMETYPE_VIDEO_AVC
                    enc = MediaCodec.createEncoderByType(mime)
                    enc.configure(makeFormat(mime), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                } else throw e
            }
            val surface = enc.createInputSurface()
            enc.start()
            encoder = enc
            streaming = true
            lastConfig = null
            startDrain(enc)

            activeCharacteristics = cm.getCameraCharacteristics(id)
            cm.openCamera(id, object : CameraDevice.StateCallback() {
                override fun onOpened(camera: CameraDevice) {
                    device = camera
                    createSession(camera, surface, fps)
                }
                override fun onDisconnected(camera: CameraDevice) {
                    camera.close()
                    event("error", JSONObject().put("msg", "cámara desconectada"))
                }
                override fun onError(camera: CameraDevice, error: Int) {
                    camera.close()
                    event("error", JSONObject().put("msg", "error de cámara $error"))
                }
            }, camHandler)

            event(
                "started",
                JSONObject().put("codec", if (mime == MediaFormat.MIMETYPE_VIDEO_HEVC) "hevc" else "h264")
                    .put("width", w).put("height", h).put("fps", fps).put("camera", id)
            )
        } catch (e: Exception) {
            streaming = false
            event("error", JSONObject().put("msg", "no se pudo iniciar: ${e.message}"))
        }
    }

    @Suppress("DEPRECATION")
    private fun createSession(camera: CameraDevice, surface: Surface, fps: Int) {
        try {
            camera.createCaptureSession(listOf(surface), object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(s: CameraCaptureSession) {
                    session = s
                    builder = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                        addTarget(surface)
                        set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(fps, fps))
                    }
                    applyControls()
                }
                override fun onConfigureFailed(s: CameraCaptureSession) {
                    event("error", JSONObject().put("msg", "resolución o fps no admitidos por la cámara"))
                }
            }, camHandler)
        } catch (e: Exception) {
            event("error", JSONObject().put("msg", "sesión de cámara: ${e.message}"))
        }
    }

    private fun applyControls() {
        val b = builder ?: return
        val s = session ?: return
        val ch = activeCharacteristics ?: return
        try {
            if (autoFocus) {
                b.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
            } else {
                b.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_OFF)
                b.set(CaptureRequest.LENS_FOCUS_DISTANCE, focusDistance)
            }
            b.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, exposureComp)
            b.set(CaptureRequest.FLASH_MODE, if (torch) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
            if (Build.VERSION.SDK_INT >= 30) {
                b.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom)
            } else {
                val rect = ch.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE)
                if (rect != null && zoom > 1f) {
                    val cw = (rect.width() / zoom).toInt()
                    val chh = (rect.height() / zoom).toInt()
                    val x = (rect.width() - cw) / 2
                    val y = (rect.height() - chh) / 2
                    b.set(CaptureRequest.SCALER_CROP_REGION, android.graphics.Rect(x, y, x + cw, y + chh))
                }
            }
            s.setRepeatingRequest(b.build(), null, camHandler)
        } catch (_: Exception) {
            // sesión cerrándose
        }
    }

    private fun startDrain(enc: MediaCodec) {
        drainThread = Thread({
            val info = MediaCodec.BufferInfo()
            while (streaming) {
                try {
                    val idx = enc.dequeueOutputBuffer(info, 100_000)
                    if (idx >= 0) {
                        val buf: ByteBuffer? = enc.getOutputBuffer(idx)
                        if (buf != null && info.size > 0) {
                            val data = ByteArray(8 + info.size)
                            var pts = info.presentationTimeUs
                            for (i in 7 downTo 0) { data[i] = (pts and 0xFF).toByte(); pts = pts shr 8 }
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            buf.get(data, 8, info.size)
                            val isConfig = info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0
                            val isKey = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                            if (isConfig) lastConfig = data
                            val flags = (if (isConfig) StreamServer.F_CONFIG else 0) or (if (isKey) StreamServer.F_KEY else 0)
                            server.send(StreamServer.T_VIDEO, flags, data)
                        }
                        enc.releaseOutputBuffer(idx, false)
                    }
                } catch (_: IllegalStateException) {
                    break
                }
            }
        }, "drain").also { it.start() }
    }

    private fun requestKeyFrame() {
        try {
            encoder?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        } catch (_: Exception) {}
    }

    private fun stopStreaming() {
        if (!streaming && encoder == null && device == null) return
        streaming = false
        try { drainThread?.join(500) } catch (_: InterruptedException) {}
        drainThread = null
        try { session?.close() } catch (_: Exception) {}
        session = null
        try { device?.close() } catch (_: Exception) {}
        device = null
        builder = null
        try { encoder?.stop() } catch (_: Exception) {}
        try { encoder?.release() } catch (_: Exception) {}
        encoder = null
        lastConfig = null
    }
}
