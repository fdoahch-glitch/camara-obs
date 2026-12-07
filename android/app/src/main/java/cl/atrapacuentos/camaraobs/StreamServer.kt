package cl.atrapacuentos.camaraobs

import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.IOException
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket

/**
 * Servidor TCP de un solo cliente (OBS). Formato de paquete: ver docs/PROTOCOL.md
 * [tipo u8][flags u8][largo u32 BE][payload]
 */
class StreamServer(
    private val port: Int,
    private val onCommand: (JSONObject) -> Unit,
    private val onClient: (Boolean) -> Unit,
) {
    companion object {
        const val T_VIDEO = 1
        const val T_CONTROL = 2
        const val T_INFO = 3
        const val F_CONFIG = 1
        const val F_KEY = 2
    }

    @Volatile private var server: ServerSocket? = null
    @Volatile private var out: DataOutputStream? = null
    @Volatile private var client: Socket? = null
    private val lock = Any()

    fun start() {
        Thread({ acceptLoop() }, "stream-server").start()
    }

    fun stop() {
        try { client?.close() } catch (_: IOException) {}
        try { server?.close() } catch (_: IOException) {}
    }

    private fun acceptLoop() {
        try {
            val s = ServerSocket()
            s.reuseAddress = true
            s.bind(InetSocketAddress(port))
            server = s
            while (!s.isClosed) {
                val c = s.accept()
                c.tcpNoDelay = true
                handle(c)
            }
        } catch (_: IOException) {
            // servidor cerrado
        }
    }

    private fun handle(c: Socket) {
        client = c
        synchronized(lock) { out = DataOutputStream(BufferedOutputStream(c.getOutputStream(), 1 shl 16)) }
        onClient(true)
        try {
            val inp = DataInputStream(BufferedInputStream(c.getInputStream()))
            while (true) {
                val type = inp.readUnsignedByte()
                inp.readUnsignedByte()
                val len = inp.readInt()
                if (len < 0 || len > 1_000_000) break
                val buf = ByteArray(len)
                inp.readFully(buf)
                if (type == T_CONTROL) {
                    try {
                        onCommand(JSONObject(String(buf, Charsets.UTF_8)))
                    } catch (_: Exception) {
                        // comando mal formado: se ignora
                    }
                }
            }
        } catch (_: IOException) {
            // cliente desconectado
        } finally {
            synchronized(lock) { out = null }
            try { c.close() } catch (_: IOException) {}
            client = null
            onClient(false)
        }
    }

    fun send(type: Int, flags: Int, payload: ByteArray): Boolean {
        synchronized(lock) {
            val o = out ?: return false
            return try {
                o.writeByte(type)
                o.writeByte(flags)
                o.writeInt(payload.size)
                o.write(payload)
                o.flush()
                true
            } catch (_: IOException) {
                out = null
                false
            }
        }
    }

    fun sendJson(type: Int, obj: JSONObject) = send(type, 0, obj.toString().toByteArray(Charsets.UTF_8))
}
