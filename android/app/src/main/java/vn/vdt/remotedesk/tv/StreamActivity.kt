package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.graphics.BitmapFactory
import android.graphics.drawable.GradientDrawable
import android.hardware.display.DisplayManager
import android.hardware.input.InputManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Display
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
 * chuyển động tương đối như Moonlight, bàn phím gửi theo tên phím của PC. Nút Quay lại của remote mở menu (cài đặt, game,
 * ngắt kết nối). TV báo kích thước màn hình để PC phát vừa đúng; hình giữ tỉ lệ.
 * Tay cầm (Bluetooth/USB) tự nhận: gửi nguyên trạng thái nút và cần sang PC, PC cắm tay cầm Xbox ảo (ViGEmBus).
 * Có tay cầm thì mở màn chọn game kiểu Steam (game Steam/Epic trên PC); Select + Start hoặc nút Quay lại để mở lại.
 * Tay cầm có hai chế độ: Xbox (cho game) và Chuột (ở desktop Windows tay cầm Xbox không làm gì: cần trái di chuột,
 * A chuột trái, B chuột phải, cần phải cuộn). Mở game từ màn chọn game thì tự sang chế độ Xbox.
 */
class StreamActivity : Activity() {
    companion object { @Volatile var active = false }  // PadReceiver không mở màn đầu chồng lên khi đang điều khiển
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
    private var padMouse = true  // tay cầm làm chuột (desktop) hay tay cầm Xbox (game)
    private var mouseAcc = FloatArray(3)
    private var q = intArrayOf(-1, -1, -1, -1)  // chất lượng PC báo trong pong: độ phân giải, khung/s, Mbps, HEVC
    private lateinit var settings: LinearLayout
    private lateinit var menuInfo: TextView
    private var qHold = 0L  // vừa đổi chất lượng: giữ giá trị mới tới khi PC báo lại (pong mỗi giây)
    private val mouseTick = object : Runnable {
        override fun run() {  // cần trái di chuột (bình phương để chỉnh nhỏ cho chính xác), cần phải cuộn
            if (padMouse && live && !libraryShown) {
                val f = { v: Int -> (v / 32767f).let { it * kotlin.math.abs(it) } }
                mouseAcc[0] += f(sticks[0]) * 22
                mouseAcc[1] -= f(sticks[1]) * 22
                mouseAcc[2] += f(sticks[3]) * 40
                val dx = mouseAcc[0].toInt()
                val dy = mouseAcc[1].toInt()
                if (dx != 0 || dy != 0) {
                    mouseAcc[0] -= dx; mouseAcc[1] -= dy
                    send(JSONObject().put("t", "r").put("dx", dx).put("dy", dy))
                }
                val w = mouseAcc[2].toInt()
                if (kotlin.math.abs(w) >= 20) { mouseAcc[2] -= w; send(JSONObject().put("t", "w").put("dy", w)) }
            }
            ui.postDelayed(this, 16)
        }
    }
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
        active = true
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
                text = "Menu"
                textSize = 34f
                setTextColor(0xFFFFFFFF.toInt())
                setPadding((48 * dp).toInt(), 0, 0, 0)
            })
            menuInfo = TextView(context).apply {
                textSize = 16f
                setTextColor(0xFF30D158.toInt())
                setPadding((48 * dp).toInt(), (2 * dp).toInt(), 0, 0)
            }
            addView(menuInfo)
            addView(TextView(context).apply {
                text = "A: chọn   B hoặc Quay lại: về màn hình PC   Select + Start hoặc Quay lại: mở lại menu này"
                textSize = 16f
                setTextColor(0xFFA1A1A6.toInt())
                setPadding((48 * dp).toInt(), (4 * dp).toInt(), 0, 0)
            })
            settings = LinearLayout(context).apply { setPadding((48 * dp).toInt(), (16 * dp).toInt(), (48 * dp).toInt(), 0) }
            addView(HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(settings) })
            addView(HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(tiles) })
        }
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(0xFF000000.toInt())
            addView(video, FrameLayout.LayoutParams(-1, -1))
            addView(library, FrameLayout.LayoutParams(-1, -1))
            addView(status, FrameLayout.LayoutParams(-2, -2, Gravity.CENTER))
        })
        input.registerInputDeviceListener(padListener, ui)
        padMouse = prefs.getBoolean("padMouse", true)
        ui.post(mouseTick)
        video.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) {
                decoder = Decoder(h.surface) { send(JSONObject().put("t", "key")) }
                connect()
            }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) {}
            override fun surfaceDestroyed(h: SurfaceHolder) {  // bấm Home: ngắt hẳn, quay lại thì surfaceCreated nối lại
                live = false
                ws?.close(1000, null)
                ws = null
                decoder?.release()
                decoder = null
            }
        })
        ui.post(ping)
    }

    override fun onDestroy() {
        leaving = true
        active = false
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
                // kích thước thật của màn TV: PC phát vừa đúng (hoặc đổi độ phân giải cho khớp) để TV không phải co giãn
                val mode = (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager).getDisplay(Display.DEFAULT_DISPLAY).mode
                auth.put("fw", maxOf(mode.physicalWidth, mode.physicalHeight)).put("fh", minOf(mode.physicalWidth, mode.physicalHeight))
                if (prefs.getBoolean("match", false)) auth.put("match", true)
                s.send(auth.toString())
            }
            // kết nối cũ (đã đóng khi bấm Home hoặc nối lại) không được làm gì nữa
            override fun onMessage(s: WebSocket, text: String) {
                val m = runCatching { JSONObject(text) }.getOrNull() ?: return
                ui.post { if (s === ws) handle(m) }
            }
            override fun onMessage(s: WebSocket, bytes: ByteString) { if (s === ws) decoder?.feed(bytes.toByteArray()) }
            override fun onClosing(s: WebSocket, code: Int, reason: String) {
                s.close(1000, null)
                ui.post { if (s === ws) ended(code) }
            }
            override fun onFailure(s: WebSocket, t: Throwable, r: Response?) {
                ui.post {
                    if (s !== ws) return@post
                    val pin = generateSequence(t) { it.cause }.any { it is CertificateException && it.message == "pin" }
                    if (pin) certChanged() else ended(0)
                }
            }
        })
    }

    /** PC đổi chứng chỉ (thường do cài lại Remote Desk trên PC): hỏi tin chứng chỉ mới hay quay lại. */
    private fun certChanged() {
        live = false
        status.visibility = View.GONE
        android.app.AlertDialog.Builder(this)
            .setTitle("Chứng chỉ của PC đã đổi")
            .setMessage("Thường do cài lại Remote Desk trên PC. Chỉ tin nếu đúng là PC của bạn và bạn vừa cài lại; nếu không, có thể có máy giả mạo PC.")
            .setPositiveButton("Tin chứng chỉ mới") { _, _ ->
                prefs.edit().remove("pin:$addr").apply()
                show("Đang kết nối tới $addr…")
                connect()
            }
            .setNegativeButton("Quay lại") { _, _ -> finish() }
            .setOnCancelListener { finish() }
            .show()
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
            "pong" -> {
                m.optLong("c").takeIf { it > 0 }?.let { lastPing = SystemClock.elapsedRealtime() - it }
                m.optJSONArray("size")?.let { fitVideo(it.optInt(0), it.optInt(1)) }
                m.optJSONArray("q")?.let { a ->
                    if (a.length() == 4 && SystemClock.elapsedRealtime() > qHold) { q = IntArray(4) { a.optInt(it) }; if (libraryShown) fillSettings() }
                }
                if (libraryShown) showInfo()
            }
        }
    }
    private var lastPing = 0L
    private var vsize = 0 to 0

    /** Giữ tỉ lệ hình của PC (16:10 trên TV 16:9 thì có viền đen), không kéo méo làm chữ nhoè. */
    private fun fitVideo(w: Int, h: Int) {
        val root = video.parent as View
        if (w <= 0 || h <= 0 || (w to h) == vsize || root.width == 0) return
        vsize = w to h
        val s = minOf(root.width.toFloat() / w, root.height.toFloat() / h)
        video.layoutParams = FrameLayout.LayoutParams((w * s).roundToInt(), (h * s).roundToInt(), Gravity.CENTER)
    }

    private fun ended(code: Int) {
        if (leaving) return
        live = false
        when (code) {
            4000 -> fatal("Một thiết bị khác đã kết nối tới PC.")
            4001 -> fatal("PC đã ngắt kết nối.")
            else -> {  // rớt mạng: thử lại sau 2 giây
                show("Mất kết nối, đang nối lại…")
                ui.postDelayed({ if (!leaving && decoder != null) { decoder?.release(); connect() } }, 2000)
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
        // cần phải: đa số tay cầm báo Z/RZ, một số (kiểu DualShock qua vài driver) báo RX/RY
        val zr = e.device?.getMotionRange(MotionEvent.AXIS_Z, e.source) != null
        val rx = if (zr) MotionEvent.AXIS_Z else MotionEvent.AXIS_RX
        val ry = if (zr) MotionEvent.AXIS_RZ else MotionEvent.AXIS_RY
        sticks = intArrayOf(Proto.stick(axis(e, MotionEvent.AXIS_X)), Proto.stick(-axis(e, MotionEvent.AXIS_Y)),
            Proto.stick(axis(e, rx)), Proto.stick(-axis(e, ry)))
        trig = intArrayOf(Proto.trigger(maxOf(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE))),
            Proto.trigger(maxOf(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS))))
        val hat = Proto.hat(e.getAxisValue(MotionEvent.AXIS_HAT_X), e.getAxisValue(MotionEvent.AXIS_HAT_Y))
        if (padMouse) {  // D-pad dạng trục -> phím mũi tên
            for ((bit, k) in listOf(1 to "UP", 2 to "DOWN", 4 to "LEFT", 8 to "RIGHT"))
                if ((hat xor padHat) and bit != 0) key(k, hat and bit != 0)
            padHat = hat
            return true
        }
        padHat = hat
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
                val combo = (e.keyCode == KeyEvent.KEYCODE_BUTTON_START && padKeys and 0x0020 != 0) ||
                    (bit == 0x0020 && padKeys and 0x0010 != 0)  // bấm nút nào trước cũng được
                if (down && combo) {
                    padKeys = 0
                    sendPad()
                    showLibrary()
                    return true
                }
                padKeys = if (down) padKeys or bit else padKeys and bit.inv()
                if (padMouse) {
                    Proto.padMouseKey(e.keyCode)?.let { key(it, down) }
                    return true
                }
            }
        }
        if (!padMouse && e.repeatCount == 0) sendPad()
        return true
    }

    // ---- màn chọn game ----

    private fun showLibrary() {
        libraryShown = true
        library.visibility = View.VISIBLE
        if (tiles.childCount == 0) fillLibrary(null)
        fillSettings()
        showInfo()
        tiles.getChildAt(0)?.requestFocus()
        send(JSONObject().put("t", "games"))
    }

    private fun setPadMouse(on: Boolean) {
        if (on == padMouse) return
        padMouse = on
        prefs.edit().putBoolean("padMouse", on).apply()
        padKeys = 0; padHat = 0
        if (!on) lastPad = "" else sendPad()  // sang chuột: nhả hết nút của tay cầm Xbox
    }

    private fun quality(k: String, v: Int) {
        send(JSONObject().put("t", "quality").put(k, v))
        val i = listOf("w", "fps", "mbps", "hevc").indexOf(k)
        if (i >= 0) { q[i] = v; qHold = SystemClock.elapsedRealtime() + 2500 }  // hiện ngay, không chờ PC báo lại
    }

    private fun showInfo() {
        menuInfo.text = "$addr  ·  ping $lastPing ms" + (if (vsize.first > 0) "  ·  ${vsize.first}×${vsize.second}" else "")
    }

    /** Hàng cài đặt trên menu: bấm để đổi sang mức kế tiếp, PC áp dụng ngay (không cần nối lại). */
    private fun fillSettings() {
        val focusedIdx = settings.indexOfChild(settings.findFocus())
        settings.removeAllViews()
        val res = intArrayOf(0, 1280, 1920, 2560, 3840)
        val fps = intArrayOf(30, 60, 90, 120, 144)
        val mbps = intArrayOf(5, 10, 20, 30, 50, 80)
        val next = { list: IntArray, cur: Int -> list.firstOrNull { it > cur } ?: list[0] }
        val resName = { w: Int -> when (w) { 0 -> "Gốc"; 1280 -> "720p"; 1920 -> "1080p"; 2560 -> "1440p"; 3840 -> "4K"; -1 -> "…"; else -> "${w}px" } }
        val disp2 = prefs.getBoolean("disp2", false)
        val items = listOf<Pair<String, () -> Unit>>(
            "Tay cầm: " + (if (padMouse) "Chuột" else "Xbox (game)") to { setPadMouse(!padMouse) },
            "Độ phân giải: " + resName(q[0]) to { quality("w", if (q[0] == 0) res[1] else if (q[0] >= 3840) 0 else next(res, q[0])) },
            "Khung hình: " + (if (q[1] < 0) "…" else q[1]) to { quality("fps", next(fps, q[1])) },
            "Bitrate: " + (if (q[2] < 0) "…" else "${q[2]} Mbps") to { quality("mbps", next(mbps, q[2])) },
            "Mã hoá: " + (if (q[3] == 1) "HEVC" else "H.264") to { quality("hevc", if (q[3] == 1) 0 else 1) },
            "Khớp độ phân giải TV: " + (if (prefs.getBoolean("match", false)) "Bật" else "Tắt") to {
                val on = !prefs.getBoolean("match", false)
                prefs.edit().putBoolean("match", on).apply()
                quality("match", if (on) 1 else 0)
            },
            "Màn hình: " + (if (disp2) "Thứ 2" else "Chính") to {
                prefs.edit().putBoolean("disp2", !disp2).apply()
                quality("disp", if (disp2) 0 else 1)
            },
        )
        val dp = resources.displayMetrics.density
        for ((label, act) in items) settings.addView(TextView(this).apply {
            text = label
            textSize = 17f
            setTextColor(0xFFFFFFFF.toInt())
            setPadding((18 * dp).toInt(), (10 * dp).toInt(), (18 * dp).toInt(), (10 * dp).toInt())
            val pill = { c: Int, edge: Boolean -> GradientDrawable().apply { cornerRadius = 30 * dp; setColor(c); if (edge) setStroke((3 * dp).toInt(), -1) } }
            background = android.graphics.drawable.StateListDrawable().apply {  // giống màn đầu: viền trắng khi được chọn
                addState(intArrayOf(android.R.attr.state_focused), pill(0xFF3A3A42.toInt(), true))
                addState(intArrayOf(), pill(0xFF2C2C30.toInt(), false))
            }
            isFocusable = true
            isClickable = true
            setOnFocusChangeListener { v, f -> v.animate().scaleX(if (f) 1.06f else 1f).scaleY(if (f) 1.06f else 1f).setDuration(120).start() }
            setOnClickListener { act(); fillSettings() }
        }, LinearLayout.LayoutParams(-2, -2).apply { rightMargin = (10 * dp).toInt() })
        if (focusedIdx >= 0) settings.getChildAt(focusedIdx)?.requestFocus()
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
        tiles.addView(tile("Màn hình PC", null, 0xFF0A84FF.toInt()) { hideLibrary() })
        for (i in 0 until (list?.length() ?: 0)) {
            val g = list!!.getJSONObject(i)
            val id = g.getString("id")
            val name = g.getString("name")
            tiles.addView(tile(name, if (g.optBoolean("art")) id else null) {
                send(JSONObject().put("t", "launch").put("id", id))
                setPadMouse(false)  // vào game: tay cầm thành tay cầm Xbox
                Toast.makeText(this, "Đang mở $name trên PC…", Toast.LENGTH_SHORT).show()
                hideLibrary()
            })
        }
        tiles.addView(tile("Ngắt kết nối", null, 0xFF7A2E2E.toInt()) { finish() })
        if (libraryShown) tiles.getChildAt(maxOf(0, focused))?.requestFocus()
    }

    /** Ô game: ảnh bìa dọc (Steam) hoặc tên trên nền màu, phóng to và viền trắng khi được chọn. */
    private fun tile(name: String, artId: String?, color: Int = 0xFF2C2C30.toInt(), onClick: () -> Unit): View {
        val dp = resources.displayMetrics.density
        val w = (170 * dp).toInt()
        val img = ImageView(this).apply { scaleType = ImageView.ScaleType.CENTER_CROP }
        val box = FrameLayout(this).apply {
            background = GradientDrawable().apply { cornerRadius = 10 * dp; setColor(color) }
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
            visibility = if (artId == null) View.INVISIBLE else View.VISIBLE  // không có bìa: tên đã ở giữa ô, khỏi lặp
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
        if (e.keyCode == KeyEvent.KEYCODE_BACK) {  // nút Quay lại của remote: mở menu (cài đặt, game, ngắt kết nối)
            if (e.action == KeyEvent.ACTION_UP) { if (live) showLibrary() else finish() }  // chưa vào được PC (đang nối, lỗi): Quay lại là thoát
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
