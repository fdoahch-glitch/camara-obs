package cl.atrapacuentos.camaraobs

import android.app.NotificationManager
import android.content.Context

/** Activa "No molestar" mientras se transmite y restaura el estado previo al terminar. */
class DndController(ctx: Context) {
    private val nm = ctx.getSystemService(NotificationManager::class.java)
    private var previous: Int? = null

    fun granted(): Boolean = nm.isNotificationPolicyAccessGranted

    /** Solo alarmas pueden sonar. Devuelve false si falta el permiso de acceso a No molestar. */
    fun enable(): Boolean {
        if (!granted()) return false
        if (previous == null) previous = nm.currentInterruptionFilter
        nm.setInterruptionFilter(NotificationManager.INTERRUPTION_FILTER_ALARMS)
        return true
    }

    fun restore() {
        val p = previous ?: return
        if (granted()) nm.setInterruptionFilter(p)
        previous = null
    }
}
