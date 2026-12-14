package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.graphics.BitmapFactory
import android.graphics.drawable.GradientDrawable
import android.hardware.input.InputManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import okhttp3.Call
import okhttp3.Callback
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import org.json.JSONObject
import java.io.IOException
import java.net.URLEncoder
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.util.concurrent.TimeUnit
import javax.net.ssl.SSLContext
import javax.net.ssl.X509TrustManager
import kotlin.math.roundToInt

/**
 * Xem và điều khiển PC: hình qua WebSocket + TLS (như app iPhone), chuột cắm vào TV được bắt (pointer capture) và gửi
 * chuyển động tương đối như Moonlight, bàn phím gửi theo tên phím của PC. Nút Quay lại của remote bấm 2 lần để thoát.
 * Tay cầm (Bluetooth/USB) tự nhận: gửi nguyên trạng thái nút và cần sang PC, PC cắm tay cầm Xbox ảo (ViGEmBus).
 * Có tay cầm thì mở màn chọn game kiểu Steam (game Steam/Epic trên PC); Select + Start để mở lại.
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
    // tay cầm: nút (bit XInput), D-pad dạng trục, cần, cò
    private var padKeys = 0
    private var padHat = 0
    private var sticks = IntArray(4)
    private var trig = IntArray(2)
    private var trigKey = IntArray(2)
    private var lastPad = ""
    private var libraryShown = false
    private lateinit var library: LinearLayout
    private lateinit var tiles: LinearLayout
    private val input by lazy { getSystemService(Context.INPUT_SERVICE) as InputManager }
    private val padListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) {
            InputDevice.getDevice(id)?.takeIf(::isPad)?.let {
                Toast.makeText(this@StreamActivity, "Đã nhận tay cầm ${it.name}. Select + Start: chọn game", Toast.LENGTH_LONG).show()
            }
        }
        override fun onInputDeviceRemoved(id: Int) {}
        override fun onInputDeviceChanged(id: Int) {}
    }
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
        val dp = resources.displayMetrics.density
        tiles = LinearLayout(this).apply { setPadding((48 * dp).toInt(), (16 * dp).toInt(), (48 * dp).toInt(), (24 * dp).toInt()) }
        library = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(0xE6101012.toInt())
            visibility = View.GONE
            addView(TextView(context).apply {
                text = "Chọn game"
                textSize = 34f
                setTextColor(0xFFFFFFFF.toInt())
                setPadding((48 * dp).toInt(), 0, 0, 0)
            })
            addView(TextView(context).apply {
                text = "A: mở game   B: về màn hình PC   Select + Start: mở lại màn này"
                textSize = 16f
                setTextColor(0xFFA1A1A6.toInt())
                setPadding((48 * dp).toInt(), (4 * dp).toInt(), 0, 0)
            })
            addView(HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(tiles) })
        }
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(0xFF000000.toInt())
            addView(video, FrameLayout.LayoutParams(-1, -1))
            addView(library, FrameLayout.LayoutParams(-1, -1))
            addView(status, FrameLayout.LayoutParams(-2, -2, Gravity.CENTER))
        })
        input.registerInputDeviceListener(padListener, ui)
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
        input.unregisterInputDeviceListener(padListener)
        ui.removeCallbacksAndMessages(null)
        ws?.close(1000, null)
        decoder?.release()
        super.onDestroy()
    }

    override fun onWindowFocusChanged(has: Boolean) {
        super.onWindowFocusChanged(has)
        if (has && !libraryShown) {
            video.requestFocus()
            video.requestPointerCapture()  // chuột của TV điều khiển thẳng chuột PC, con trỏ thấy trong hình
        }
    }

    // ---- mạng ----

    private val client by lazy {
        val tm = pinning(addr)
        val ssl = SSLContext.getInstance("TLS").apply { init(null, arrayOf(tm), null) }
        OkHttpClient.Builder().sslSocketFactory(ssl.socketFactory, tm).hostnameVerifier { _, _ -> true }
            .connectTimeout(8, TimeUnit.SECONDS).readTimeout(0, TimeUnit.SECONDS).build()
    }

    private fun connect() {
        ws = client.newWebSocket(Request.Builder().url("wss://$addr/ws").build(), object : WebSocketListener() {
            override fun onOpen(s: WebSocket, r: Response) {
                val auth = JSONObject().put("hevc", Decoder.hevcSupported)
                prefs.getString("tok:$addr", null)?.let { auth.put("token", it) }
                if (pass.isNotEmpty()) auth.put("user", user).put("pass", pass)
                if (prefs.getBoolean("disp2", false)) auth.put("disp", 1)  // TV là màn hình thứ 2 của PC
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
                if (!libraryShown && lastPad.isEmpty() && InputDevice.getDeviceIds().any { InputDevice.getDevice(it)?.let(::isPad) == true })
                    showLibrary()  // có tay cầm: vào thẳng màn chọn game như Steam Big Picture
            }
            "games" -> fillLibrary(m.optJSONArray("list"))
            "nopad" -> Toast.makeText(this, "PC chưa cài ViGEmBus (driver tay cầm ảo) nên game chưa nhận tay cầm. " +
                "Cài từ github.com/nefarius/ViGEmBus/releases trên PC.", Toast.LENGTH_LONG).show()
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

    // ---- tay cầm ----

    private fun isPad(d: InputDevice) = d.supportsSource(InputDevice.SOURCE_GAMEPAD) || d.supportsSource(InputDevice.SOURCE_JOYSTICK)

    private fun sendPad() {
        val m = JSONObject().put("t", "pad").put("b", padKeys or padHat)
            .put("lt", maxOf(trig[0], trigKey[0])).put("rt", maxOf(trig[1], trigKey[1]))
            .put("lx", sticks[0]).put("ly", sticks[1]).put("rx", sticks[2]).put("ry", sticks[3])
        val s = m.toString()
        if (s != lastPad) { lastPad = s; send(m) }
    }

    private fun axis(e: MotionEvent, a: Int): Float {  // bỏ vùng chết của cần (flat) do tay cầm báo
        val v = e.getAxisValue(a)
        val flat = e.device?.getMotionRange(a, e.source)?.flat ?: 0f
        return if (kotlin.math.abs(v) <= flat) 0f else v
    }

    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (!e.isFromSource(InputDevice.SOURCE_JOYSTICK) || e.actionMasked != MotionEvent.ACTION_MOVE || libraryShown)
            return super.onGenericMotionEvent(e)  // màn chọn game: Android tự đổi cần thành phím mũi tên để chọn
        sticks = intArrayOf(Proto.stick(axis(e, MotionEvent.AXIS_X)), Proto.stick(-axis(e, MotionEvent.AXIS_Y)),
            Proto.stick(axis(e, MotionEvent.AXIS_Z)), Proto.stick(-axis(e, MotionEvent.AXIS_RZ)))
        trig = intArrayOf(Proto.trigger(maxOf(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE))),
            Proto.trigger(maxOf(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS))))
        padHat = Proto.hat(e.getAxisValue(MotionEvent.AXIS_HAT_X), e.getAxisValue(MotionEvent.AXIS_HAT_Y))
        sendPad()
        return true
    }

    /** Nút tay cầm: true nếu đã xử lý. */
    private fun padKey(e: KeyEvent): Boolean {
        if (e.device?.let(::isPad) != true) return false
        val down = e.action == KeyEvent.ACTION_DOWN
        when (e.keyCode) {
            KeyEvent.KEYCODE_BUTTON_L2 -> trigKey[0] = if (down) 255 else 0
            KeyEvent.KEYCODE_BUTTON_R2 -> trigKey[1] = if (down) 255 else 0
            else -> {
                val bit = Proto.padButton(e.keyCode)
                if (bit == 0) return false
                // Select + Start: mở màn chọn game (không gửi Start sang PC)
                if (e.keyCode == KeyEvent.KEYCODE_BUTTON_START && down && padKeys and 0x0020 != 0) {
                    padKeys = 0
                    sendPad()
                    showLibrary()
                    return true
                }
                padKeys = if (down) padKeys or bit else padKeys and bit.inv()
            }
        }
        if (e.repeatCount == 0) sendPad()
        return true
    }

    // ---- màn chọn game ----

    private fun showLibrary() {
        libraryShown = true
        library.visibility = View.VISIBLE
        if (tiles.childCount == 0) fillLibrary(null)
        tiles.getChildAt(0)?.requestFocus()
        send(JSONObject().put("t", "games"))
    }

    private fun hideLibrary() {
        libraryShown = false
        library.visibility = View.GONE
        video.requestFocus()
        video.requestPointerCapture()
    }

    private fun fillLibrary(list: org.json.JSONArray?) {
        val focused = tiles.indexOfChild(tiles.findFocus()?.let { f -> generateSequence(f) { it.parent as? View }.firstOrNull { it.parent == tiles } })
        tiles.removeAllViews()
        tiles.addView(tile("Màn hình PC", null) { hideLibrary() })
        for (i in 0 until (list?.length() ?: 0)) {
            val g = list!!.getJSONObject(i)
            val id = g.getString("id")
            val name = g.getString("name")
            tiles.addView(tile(name, if (g.optBoolean("art")) id else null) {
                send(JSONObject().put("t", "launch").put("id", id))
                Toast.makeText(this, "Đang mở $name trên PC…", Toast.LENGTH_SHORT).show()
                hideLibrary()
            })
        }
        tiles.addView(tile("Ngắt kết nối", null) { finish() })
        if (libraryShown) tiles.getChildAt(maxOf(0, focused))?.requestFocus()
    }

    /** Ô game: ảnh bìa dọc (Steam) hoặc tên trên nền màu, phóng to và viền trắng khi được chọn. */
    private fun tile(name: String, artId: String?, onClick: () -> Unit): View {
        val dp = resources.displayMetrics.density
        val w = (170 * dp).toInt()
        val img = ImageView(this).apply { scaleType = ImageView.ScaleType.CENTER_CROP }
        val box = FrameLayout(this).apply {
            background = GradientDrawable().apply { cornerRadius = 10 * dp; setColor(0xFF2C2C30.toInt()) }
            clipToOutline = true
            addView(TextView(context).apply {
                text = name
                textSize = 18f
                gravity = Gravity.CENTER
                setTextColor(0xFFFFFFFF.toInt())
                setPadding((12 * dp).toInt(), 0, (12 * dp).toInt(), 0)
            }, FrameLayout.LayoutParams(-1, -1))
            addView(img, FrameLayout.LayoutParams(-1, -1))
        }
        val label = TextView(this).apply {
            text = name
            textSize = 15f
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setTextColor(0xFFA1A1A6.toInt())
            setPadding(0, (8 * dp).toInt(), 0, 0)
        }
        artId?.let { loadArt(it, img) }
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            isFocusable = true
            setPadding((10 * dp).toInt(), (10 * dp).toInt(), (10 * dp).toInt(), 0)
            addView(box, LinearLayout.LayoutParams(w, w * 3 / 2))
            addView(label, LinearLayout.LayoutParams(w, -2))
            setOnClickListener { onClick() }
            setOnFocusChangeListener { v, f ->
                v.animate().scaleX(if (f) 1.08f else 1f).scaleY(if (f) 1.08f else 1f).setDuration(120).start()
                box.foreground = if (f) GradientDrawable().apply { cornerRadius = 10 * dp; setStroke((3 * dp).toInt(), -1) } else null
                label.setTextColor(if (f) -1 else 0xFFA1A1A6.toInt())
            }
        }
    }

    private fun loadArt(id: String, into: ImageView) {
        val tok = prefs.getString("tok:$addr", null) ?: return
        val req = Request.Builder().url("https://$addr/art?id=" + URLEncoder.encode(id, "UTF-8")).header("X-Token", tok).build()
        client.newCall(req).enqueue(object : Callback {
            override fun onFailure(call: Call, e: IOException) {}
            override fun onResponse(call: Call, r: Response) {
                val bmp = r.use { if (it.isSuccessful) it.body?.byteStream()?.let(BitmapFactory::decodeStream) else null } ?: return
                ui.post { into.setImageBitmap(bmp) }
            }
        })
    }

    override fun dispatchKeyEvent(e: KeyEvent): Boolean {
        if (libraryShown) {  // màn chọn game: mũi tên/cần để chọn, A để mở (Android đổi A thành phím chọn), B để đóng
            val back = e.keyCode == KeyEvent.KEYCODE_BUTTON_B || e.keyCode == KeyEvent.KEYCODE_BACK || e.keyCode == KeyEvent.KEYCODE_ESCAPE
            if (back) { if (e.action == KeyEvent.ACTION_UP) hideLibrary(); return true }
            return super.dispatchKeyEvent(e)
        }
        if (padKey(e)) return true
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
