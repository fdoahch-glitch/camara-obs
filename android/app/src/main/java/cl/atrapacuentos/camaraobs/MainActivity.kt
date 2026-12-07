package cl.atrapacuentos.camaraobs

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.Gravity
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import java.net.Inet4Address
import java.net.NetworkInterface

/** Pantalla mínima: el control real lo hace OBS. Aquí solo se inicia el servidor y se ven las IP. */
class MainActivity : Activity() {
    private lateinit var status: TextView

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(48, 96, 48, 48)
        }
        status = TextView(this).apply { textSize = 16f }
        val start = Button(this).apply {
            text = "Iniciar servidor"
            setOnClickListener { startServer() }
        }
        val stop = Button(this).apply {
            text = "Detener"
            setOnClickListener {
                stopService(Intent(this@MainActivity, CameraService::class.java))
                refresh()
            }
        }
        val dndBtn = Button(this).apply {
            text = "Permitir acceso a No molestar"
            setOnClickListener { startActivity(Intent(Settings.ACTION_NOTIFICATION_POLICY_ACCESS_SETTINGS)) }
        }
        root.addView(status)
        root.addView(start)
        root.addView(stop)
        root.addView(dndBtn)
        setContentView(root)
    }

    override fun onResume() {
        super.onResume()
        refresh()
    }

    private fun startServer() {
        val needed = mutableListOf(Manifest.permission.CAMERA)
        if (Build.VERSION.SDK_INT >= 33) needed.add(Manifest.permission.POST_NOTIFICATIONS)
        val missing = needed.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) {
            requestPermissions(missing.toTypedArray(), 1)
            return
        }
        startForegroundService(Intent(this, CameraService::class.java))
        status.postDelayed({ refresh() }, 500)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) startServer()
        else status.text = "Falta el permiso de cámara."
    }

    private fun refresh() {
        val ips = try {
            NetworkInterface.getNetworkInterfaces().toList().flatMap { ni ->
                ni.inetAddresses.toList()
                    .filter { it is Inet4Address && !it.isLoopbackAddress }
                    .map { "${ni.name}: ${it.hostAddress}" }
            }
        } catch (_: Exception) { emptyList() }
        val dnd = getSystemService(android.app.NotificationManager::class.java).isNotificationPolicyAccessGranted
        status.text = buildString {
            append(if (CameraService.running) "Servidor activo en el puerto ${CameraService.PORT}\n" else "Servidor detenido\n")
            append("\nDirecciones para OBS:\n")
            append(if (ips.isEmpty()) "(sin red)" else ips.joinToString("\n"))
            append("\n\nNo molestar: ${if (dnd) "permiso concedido" else "falta permiso (botón de abajo)"}")
        }
    }
}
