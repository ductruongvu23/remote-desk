package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import android.widget.Toast
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import org.json.JSONObject
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.util.concurrent.TimeUnit
import javax.net.ssl.SSLContext
import javax.net.ssl.X509TrustManager
import kotlin.math.roundToInt

/**
 * Xem và điều khiển PC: hình qua WebSocket + TLS (như app iPhone), chuột cắm vào TV được bắt (pointer capture) và gửi
 * chuyển động tương đối như Moonlight, bàn phím gửi theo tên phím của PC. Nút Quay lại của remote bấm 2 lần để thoát.
 */
class StreamActivity : Activity() {
    private lateinit var video: SurfaceView
    private lateinit var status: TextView
    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private var ws: WebSocket? = null
    private var decoder: Decoder? = null
    private lateinit var addr: String
    private var user = ""
    private var pass = ""
    private var live = false
    private var leaving = false
    private var backAt = 0L
    private var accX = 0f
    private var accY = 0f
    private val ping = object : Runnable {
        override fun run() {
            if (live) send(JSONObject().put("t", "ping").put("c", SystemClock.elapsedRealtime()))
            ui.postDelayed(this, 1000)
        }
    }

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        addr = intent.getStringExtra("addr")!!
        user = intent.getStringExtra("user") ?: ""
        pass = intent.getStringExtra("pass") ?: ""
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        @Suppress("DEPRECATION")
        window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        video = SurfaceView(this).apply {
            isFocusable = true
            isFocusableInTouchMode = true
            setOnCapturedPointerListener { _, e -> pointer(e) }
        }
        status = TextView(this).apply {
            textSize = 24f
            setTextColor(0xFFFFFFFF.toInt())
            setBackgroundColor(0xCC000000.toInt())
            setPadding(48, 32, 48, 32)
            text = "Đang kết nối tới $addr…"
        }
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(0xFF000000.toInt())
            addView(video, FrameLayout.LayoutParams(-1, -1))
            addView(status, FrameLayout.LayoutParams(-2, -2, Gravity.CENTER))
        })
        video.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) {
                decoder = Decoder(h.surface) { send(JSONObject().put("t", "key")) }
                connect()
            }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) {}
            override fun surfaceDestroyed(h: SurfaceHolder) {
                ws?.close(1000, null)
                decoder?.release()
            }
        })
        ui.post(ping)
    }

    override fun onDestroy() {
        leaving = true
        ui.removeCallbacksAndMessages(null)
        ws?.close(1000, null)
        decoder?.release()
        super.onDestroy()
    }

    override fun onWindowFocusChanged(has: Boolean) {
        super.onWindowFocusChanged(has)
        if (has) {
            video.requestFocus()
            video.requestPointerCapture()  // chuột của TV điều khiển thẳng chuột PC, con trỏ thấy trong hình
        }
    }

    // ---- mạng ----

    private fun connect() {
        val tm = pinning(addr)
        val ssl = SSLContext.getInstance("TLS").apply { init(null, arrayOf(tm), null) }
        val client = OkHttpClient.Builder().sslSocketFactory(ssl.socketFactory, tm).hostnameVerifier { _, _ -> true }
            .connectTimeout(8, TimeUnit.SECONDS).readTimeout(0, TimeUnit.SECONDS).build()
        ws = client.newWebSocket(Request.Builder().url("wss://$addr/ws").build(), object : WebSocketListener() {
            override fun onOpen(s: WebSocket, r: Response) {
                val auth = JSONObject().put("hevc", Decoder.hevcSupported)
                prefs.getString("tok:$addr", null)?.let { auth.put("token", it) }
                if (pass.isNotEmpty()) auth.put("user", user).put("pass", pass)
                s.send(auth.toString())
            }
            override fun onMessage(s: WebSocket, text: String) { ui.post { handle(JSONObject(text)) } }
            override fun onMessage(s: WebSocket, bytes: ByteString) { decoder?.feed(bytes.toByteArray()) }
            override fun onClosing(s: WebSocket, code: Int, reason: String) {
                s.close(1000, null)
                ui.post { ended(code) }
            }
            override fun onFailure(s: WebSocket, t: Throwable, r: Response?) {
                ui.post {
                    val pin = generateSequence(t) { it.cause }.any { it is CertificateException && it.message == "pin" }
                    if (pin) show("Chứng chỉ của PC đã đổi (thường do cài lại Remote Desk trên PC). Nếu đúng là PC của bạn: " +
                        "ở màn đầu giữ lâu PC này để quên, rồi kết nối lại.")
                    else ended(0)
                }
            }
        })
    }

    /** Chứng chỉ tự ký của PC: tin lần đầu và ghi nhớ SHA-256; lần sau khác thì từ chối (chống giả PC). */
    private fun pinning(a: String) = object : X509TrustManager {
        override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {
            val h = Proto.sha256(chain[0].encoded)
            val pinned = prefs.getString("pin:$a", null)
            if (pinned == null) prefs.edit().putString("pin:$a", h).apply()
            else if (pinned != h) throw CertificateException("pin")
        }
        override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) = throw CertificateException()
        override fun getAcceptedIssuers() = arrayOf<X509Certificate>()
    }

    private fun handle(m: JSONObject) {
        when (m.optString("t")) {
            "hello" -> {
                m.optString("token").takeIf { it.length == 64 }?.let { prefs.edit().putString("tok:$addr", it).apply() }
                val hosts = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() && it != addr }
                prefs.edit().putString("hosts", (listOf(addr) + hosts).joinToString("\n")).apply()
                pass = ""  // đã có khoá thiết bị: không giữ mật khẩu nữa
                live = true
                status.visibility = View.GONE
            }
            "badlogin" -> {
                prefs.edit().remove("tok:$addr").apply()
                fatal("Sai tên hoặc mật khẩu, hoặc PC đã đổi tài khoản. Dùng tài khoản tạo trên cửa sổ Remote Desk ở PC.")
            }
            "noaccount" -> fatal("PC chưa có tài khoản. Mở Remote Desk trên PC và bấm \"Tạo tài khoản\".")
            "locked" -> fatal("Nhập sai quá nhiều lần nên PC tạm khoá địa chỉ này. Thử lại sau vài phút.")
            "pong" -> m.optLong("c").takeIf { it > 0 }?.let { lastPing = SystemClock.elapsedRealtime() - it }
        }
    }
    private var lastPing = 0L

    private fun ended(code: Int) {
        if (leaving) return
        live = false
        when (code) {
            4000 -> fatal("Một thiết bị khác đã kết nối tới PC.")
            4001 -> fatal("PC đã ngắt kết nối.")
            else -> {  // rớt mạng: thử lại sau 2 giây
                show("Mất kết nối, đang nối lại…")
                ui.postDelayed({ if (!leaving) { decoder?.release(); connect() } }, 2000)
            }
        }
    }

    private fun fatal(msg: String) {
        leaving = true
        show(msg)
        ws?.close(1000, null)
        ui.postDelayed({ finish() }, 4000)
    }

    private fun show(msg: String) {
        status.text = msg
        status.visibility = View.VISIBLE
    }

    private fun send(m: JSONObject) { if (live) ws?.send(m.toString()) }

    // ---- chuột, bàn phím ----

    private fun key(name: String, down: Boolean) = send(JSONObject().put("t", "k").put("keys", name).put("d", if (down) 1 else 0))

    private fun pointer(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_MOVE -> {  // chuột bị bắt: toạ độ là độ dời, cộng cả các mẫu dồn trong sự kiện
                for (h in 0 until e.historySize) { accX += e.getHistoricalX(h); accY += e.getHistoricalY(h) }
                accX += e.x
                accY += e.y
                val dx = accX.roundToInt()
                val dy = accY.roundToInt()
                if (dx != 0 || dy != 0) {
                    accX -= dx
                    accY -= dy
                    send(JSONObject().put("t", "r").put("dx", dx).put("dy", dy))
                }
            }
            MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
                val b = when (e.actionButton) {
                    MotionEvent.BUTTON_PRIMARY -> "LMB"
                    MotionEvent.BUTTON_SECONDARY -> "RMB"
                    MotionEvent.BUTTON_TERTIARY -> "MMB"
                    else -> return true
                }
                key(b, e.actionMasked == MotionEvent.ACTION_BUTTON_PRESS)
            }
            MotionEvent.ACTION_SCROLL -> {
                val v = e.getAxisValue(MotionEvent.AXIS_VSCROLL)
                val hz = e.getAxisValue(MotionEvent.AXIS_HSCROLL)
                send(JSONObject().put("t", "w").put("dy", (v * 120).roundToInt()).put("dx", (hz * 120).roundToInt()))
            }
        }
        return true
    }

    override fun dispatchKeyEvent(e: KeyEvent): Boolean {
        if (e.keyCode == KeyEvent.KEYCODE_BACK) {  // nút Quay lại của remote (bàn phím có Esc riêng)
            if (e.action == KeyEvent.ACTION_UP) {
                val now = SystemClock.elapsedRealtime()
                if (now - backAt < 2000) finish()
                else {
                    backAt = now
                    Toast.makeText(this, "Bấm Quay lại lần nữa để thoát" + if (lastPing > 0) " (ping $lastPing ms)" else "",
                        Toast.LENGTH_SHORT).show()
                }
            }
            return true
        }
        val name = Proto.keyName(e.keyCode) ?: return super.dispatchKeyEvent(e)
        when (e.action) {
            KeyEvent.ACTION_DOWN -> key(name, true)  // giữ phím: hệ thống lặp ACTION_DOWN như bàn phím thật
            KeyEvent.ACTION_UP -> key(name, false)
        }
        return true
    }
}
