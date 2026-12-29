package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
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
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import okhttp3.Call
import okhttp3.Callback
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import org.json.JSONArray
import org.json.JSONObject
import java.io.IOException
import java.net.URLEncoder
import java.security.cert.CertificateException
import kotlin.math.roundToInt

/**
 * Xem và điều khiển PC: hình qua WebSocket + TLS (như app iPhone), chuột cắm vào TV được bắt (pointer capture) và gửi
 * chuyển động tương đối như Moonlight, bàn phím gửi theo tên phím của PC. Nút Quay lại của remote mở menu (cài đặt, game,
 * ngắt kết nối). TV báo kích thước màn hình để PC phát vừa đúng; hình giữ tỉ lệ.
 * Tay cầm (Bluetooth/USB) tự nhận: gửi nguyên trạng thái nút và cần sang PC, PC cắm tay cầm Xbox ảo (ViGEmBus).
 * Có tay cầm thì mở ngay menu với hàng game kiểu Steam (game Steam/Epic trên PC); Select + Start hoặc nút Quay lại để mở lại.
 * Tay cầm có hai chế độ: Xbox (cho game) và Chuột (ở desktop Windows tay cầm Xbox không làm gì: cần trái di chuột,
 * A chuột trái, B chuột phải, cần phải cuộn). Mở game từ màn chọn game thì tự sang chế độ Xbox.
 */
class StreamActivity : Activity() {
    companion object { @Volatile var active = false }  // PadReceiver không mở màn đầu chồng lên khi đang điều khiển
    private lateinit var video: SurfaceView
    private lateinit var stage: Stage  // lúc chưa có hình: hình nền và tên của PC như ở màn đầu, kèm trạng thái
    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private var ws: WebSocket? = null
    private var decoder: Decoder? = null
    private var sound: Sound? = null
    private lateinit var addr: String
    private lateinit var name: String
    private var pic: Bitmap? = null  // hình nền của PC, TV đã giữ từ lần trước
    private lateinit var pcScreen: Screen  // PC này trong menu
    private val client by lazy { Net.client(prefs, addr) }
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
    private var dark = ""  // vì sao PC chưa có hình (đang khoá, hỏi quyền quản trị), do PC báo
    private var padMouse = true  // tay cầm làm chuột (desktop) hay tay cầm Xbox (game)
    private var mouseAcc = FloatArray(3)
    private var q = intArrayOf(-1, -1, -1, -1)  // chất lượng PC báo trong pong: độ phân giải, khung/s, Mbps, HEVC
    private lateinit var settings: LinearLayout
    private lateinit var menuTitle: TextView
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
                Toast.makeText(this@StreamActivity, "Đã nhận tay cầm ${it.name}. Bấm Select + Start để mở menu.", Toast.LENGTH_LONG).show()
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
        name = prefs.getString("name:$addr", null) ?: intent.getStringExtra("name") ?: addr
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
        pic = Walls.cached(this, addr)
        pcScreen = Screen(this, 317)
        stage = Stage(this)
        paint()
        show("Đang kết nối…")
        menuTitle = label("", 34f, bold = true)
        menuInfo = label("", 16f, SLATE)
        tiles = LinearLayout(this).apply {
            clipChildren = false
            clipToPadding = false
            setPadding(dp(47), dp(34), dp(52), dp(14))  // ô đang chọn lớn lên phía trên
        }
        settings = LinearLayout(this).apply { setPadding(dp(52), 0, dp(52), 0) }
        library = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(0xE60F1317.toInt())
            visibility = View.GONE
            for (v in listOf(menuTitle, menuInfo)) addView(v, lp(-1, -2) { leftMargin = dp(52); rightMargin = dp(52) })
            addView(scroller(tiles))
            addView(scroller(settings))
        }
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(0xFF000000.toInt())
            addView(video, FrameLayout.LayoutParams(-1, -1))
            addView(library, FrameLayout.LayoutParams(-1, -1))
            addView(stage, FrameLayout.LayoutParams(-1, -1))
        })
        input.registerInputDeviceListener(padListener, ui)
        padMouse = prefs.getBoolean("padMouse", true)
        ui.post(mouseTick)
        video.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) {
                decoder = Decoder(h.surface) { send(JSONObject().put("t", "key")) }.apply { rotation = prefs.getInt("rot", 0) }
                setSound(prefs.getBoolean("sound", true))
                connect()
            }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) {}
            override fun surfaceDestroyed(h: SurfaceHolder) {  // bấm Home: ngắt hẳn, quay lại thì surfaceCreated nối lại
                live = false
                ws?.close(1000, null)
                ws = null
                decoder?.release()
                decoder = null
                setSound(false)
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
        setSound(false)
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

    private fun connect() {
        ws = client.newWebSocket(Request.Builder().url("wss://$addr/ws").build(), object : WebSocketListener() {
            override fun onOpen(s: WebSocket, r: Response) {
                val auth = JSONObject().put("hevc", Decoder.hevcSupported).put("audio", sound != null)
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
            override fun onMessage(s: WebSocket, bytes: ByteString) {
                if (s !== ws || bytes.size < 2) return
                if (bytes[0] == Sound.FLAG) sound?.play(bytes.toByteArray()) else decoder?.feed(bytes.toByteArray())
            }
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

    /** PC đổi chứng chỉ (thường do PC sang mạng khác, cài lại Windows): hỏi tin chứng chỉ mới hay quay lại. */
    private fun certChanged() {
        live = false
        android.app.AlertDialog.Builder(this)
            .setTitle("Chứng chỉ của PC đã đổi")
            .setMessage("Thường do PC chuyển sang mạng khác hoặc mới cài lại Windows. Chỉ tin nếu đúng là PC của bạn; nếu không, có thể có máy giả mạo để lấy mật khẩu.")
            .setPositiveButton("Tin chứng chỉ mới") { _, _ ->
                prefs.edit().remove("pin:$addr").apply()
                connect()
            }
            .setNegativeButton("Quay lại") { _, _ -> finish() }
            .setOnCancelListener { finish() }
            .show()
    }

    private fun handle(m: JSONObject) {
        when (m.optString("t")) {
            "hello" -> {
                m.optString("token").takeIf { it.length == 64 }?.let { prefs.edit().putString("tok:$addr", it).apply() }
                val hosts = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() && it != addr }
                prefs.edit().putString("hosts", (listOf(addr) + hosts).joinToString("\n")).apply()
                m.optString("name").takeIf { it.isNotEmpty() }?.let { name = it; prefs.edit().putString("name:$addr", it).apply() }  // màn đầu hiện tên thay cho IP
                pass = ""  // đã có khoá thiết bị: không giữ mật khẩu nữa
                live = true
                paint()  // tên PC vừa biết
                if (pic == null) Thread { Walls.fetch(this, prefs, addr)?.let { p -> ui.post { pic = p; paint() } } }.start()  // lần đầu vào PC này
                dark = ""
                stage.visibility = View.GONE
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
                    val now = IntArray(4) { a.optInt(it, -1) }
                    if (SystemClock.elapsedRealtime() > qHold && !now.contentEquals(q)) { q = now; if (libraryShown) fillSettings() }
                }
                m.optString("dark").let { if (it != dark) { dark = it; cover() } }
                if (libraryShown) showInfo()
            }
        }
    }

    /** Lý do chưa có hình phủ lên màn, trừ lúc mở menu: vẫn phải ngắt kết nối hay đổi màn hình được. */
    private fun cover() { if (dark.isEmpty() || libraryShown) stage.visibility = View.GONE else show(dark) }
    private var lastPing = 0L
    private var vsize = 0 to 0

    private fun setSound(on: Boolean) {
        sound?.release()
        sound = if (on) Sound() else null
    }

    /** TV treo dọc: xoay hình mỗi lần 90 độ. Bộ giải mã phải mở lại từ khung khoá mới. */
    private fun rotate() {
        val r = (prefs.getInt("rot", 0) + 90) % 360
        prefs.edit().putInt("rot", r).apply()
        val size = vsize
        vsize = 0 to 0
        fitVideo(size.first, size.second)
        decoder?.rotation = r
        decoder?.release()
        send(JSONObject().put("t", "key"))
    }

    /** Giữ tỉ lệ hình của PC (16:10 trên TV 16:9 thì có viền đen), không kéo méo làm chữ nhoè. */
    private fun fitVideo(w: Int, h: Int) {
        val root = video.parent as View
        if (w <= 0 || h <= 0 || (w to h) == vsize || root.width == 0) return
        vsize = w to h
        val (a, b) = if (prefs.getInt("rot", 0) % 180 == 0) w to h else h to w  // xoay 90/270 độ: hai cạnh đổi chỗ
        val s = minOf(root.width.toFloat() / a, root.height.toFloat() / b)
        video.layoutParams = FrameLayout.LayoutParams((a * s).roundToInt(), (b * s).roundToInt(), Gravity.CENTER)
    }

    private fun ended(code: Int) {
        if (leaving) return
        live = false
        when (code) {
            4000 -> fatal("Một thiết bị khác đã kết nối tới PC.")
            4001 -> fatal("PC đã ngắt kết nối.")
            else -> {  // rớt mạng: thử lại sau 2 giây
                show("Mất kết nối. Đang nối lại…")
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

    private fun paint() {
        stage.wall(name to pic, { Walls.drawable(this, pic, name) }, true)
        pcScreen.show(Walls.drawable(this, pic, name), true)
    }

    private fun show(msg: String) {
        stage.say(name, msg, false)
        stage.visibility = View.VISIBLE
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

    /** Có cần analog mới là tay cầm: thiết bị ảo của TV ("virtual-search", remote trên điện thoại) cũng tự nhận là GAMEPAD. */
    private fun isPad(d: InputDevice) = d.supportsSource(InputDevice.SOURCE_JOYSTICK)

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
        cover()
        video.releasePointerCapture()  // chuột cắm vào TV bấm được trong menu
        video.isFocusable = false  // PC 16:10: khung hình hẹp hơn màn, bấm sang trái từng nhảy vào khung hình phía sau menu
        menuTitle.text = name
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
        menuInfo.text = (if (vsize.first > 0) "Hình ${vsize.first}×${vsize.second}, trễ $lastPing ms. " else "") +
            if (PadReceiver.pads().isEmpty()) "Bấm Quay lại để về màn hình PC, bấm lần nữa để mở lại menu."
            else "Bấm B để về màn hình PC, Select + Start để mở lại menu."
    }

    /** Hàng nút dưới menu: bấm để đổi sang mức kế tiếp, PC áp dụng ngay (không cần nối lại). */
    private fun fillSettings() {
        val at = settings.indexOfChild(settings.focusedChild)
        settings.removeAllViews()
        val res = intArrayOf(0, 1280, 1920, 2560, 3840)
        val fps = intArrayOf(30, 60, 90, 120, 144)
        val mbps = intArrayOf(5, 10, 20, 30, 50, 80)
        val next = { list: IntArray, cur: Int -> list.firstOrNull { it > cur } ?: list[0] }
        val resName = { w: Int -> when (w) { 0 -> "Gốc"; 1280 -> "720p"; 1920 -> "1080p"; 2560 -> "1440p"; 3840 -> "4K"; -1 -> "…"; else -> "${w}px" } }
        val disp2 = prefs.getBoolean("disp2", false)
        val match = prefs.getBoolean("match", false)
        fun add(what: String, value: String, act: () -> Unit) = settings.addView(LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            background = focusBox(BTN)
            setPadding(dp(16), dp(8), dp(16), dp(9))
            if (what.isNotEmpty()) addView(label(what, 13f, SLATE))
            addView(label(value, 17f))
            isFocusable = true
            setOnClickListener { act(); fillSettings() }
        }, lp(-2, -1) { rightMargin = dp(8) })
        add("", "Ngắt kết nối") { finish() }
        add("Tay cầm", if (padMouse) "Làm chuột" else "Xbox, để chơi game") { setPadMouse(!padMouse) }
        add("Tiếng của PC", if (sound != null) "Bật" else "Tắt") {
            val on = sound == null
            prefs.edit().putBoolean("sound", on).apply()
            setSound(on)
            send(JSONObject().put("t", "audio").put("on", if (on) 1 else 0))  // tắt thì PC thôi gửi, đỡ tốn mạng
        }
        add("Độ phân giải", resName(q[0])) { quality("w", if (q[0] == 0) res[1] else if (q[0] >= 3840) 0 else next(res, q[0])) }
        add("Khung hình", if (q[1] < 0) "…" else "${q[1]} khung/s") { quality("fps", next(fps, q[1])) }
        add("Bitrate", if (q[2] < 0) "…" else "${q[2]} Mbps") { quality("mbps", next(mbps, q[2])) }
        add("Mã hoá", if (q[3] == 1) "HEVC" else "H.264") { quality("hevc", if (q[3] == 1) 0 else 1) }
        add("Màn hình của PC", if (disp2) "Thứ 2" else "Chính") {
            prefs.edit().putBoolean("disp2", !disp2).apply()
            quality("disp", if (disp2) 0 else 1)
        }
        add("Khớp độ phân giải với TV", if (match) "Bật" else "Tắt") {
            prefs.edit().putBoolean("match", !match).apply()
            quality("match", if (match) 0 else 1)
        }
        add("Xoay hình", "${prefs.getInt("rot", 0)}°") { rotate() }
        if (at >= 0) settings.getChildAt(at)?.requestFocus()
    }

    private fun hideLibrary() {
        libraryShown = false
        library.visibility = View.GONE
        if (live) cover()
        video.isFocusableInTouchMode = true  // kèm luôn isFocusable
        video.requestFocus()
        video.requestPointerCapture()
    }

    /** Hàng trên của menu: màn hình PC rồi tới các game, ảnh bìa dọc 2:3 cao bằng màn hình PC. */
    private fun fillLibrary(list: JSONArray?) {
        val at = tiles.indexOfChild(tiles.focusedChild)
        val below = settings.focusedChild != null  // danh sách game tới lúc đang ở hàng dưới: để yên
        val add = { v: View -> tiles.addView(v, lp(-2, -2) { rightMargin = dp(8) }) }
        tiles.removeAllViews()
        (pcScreen.parent as? ViewGroup)?.removeView(pcScreen)
        add(tile(pcScreen, 317, Screen.tall(317), "Màn hình PC") { hideLibrary() })
        for (i in 0 until (list?.length() ?: 0)) {
            val g = list!!.getJSONObject(i)
            val id = g.getString("id")
            val game = g.getString("name")
            val art = ImageView(this).apply { scaleType = ImageView.ScaleType.CENTER_CROP }
            val cover = FrameLayout(this).apply {
                background = box(BTN, 8)
                clipToOutline = true
                addView(label(game, 17f).apply { gravity = Gravity.CENTER; setPadding(dp(12), 0, dp(12), 0) }, FrameLayout.LayoutParams(-1, -1))
                addView(art, FrameLayout.LayoutParams(-1, -1))
            }
            val hasArt = g.optBoolean("art")
            if (hasArt) loadArt(id, art)
            add(tile(cover, 140, Screen.tall(317), if (hasArt) game else "") {  // không có bìa: tên đã ở giữa ô, khỏi lặp
                send(JSONObject().put("t", "launch").put("id", id))
                setPadMouse(false)  // vào game: tay cầm thành tay cầm Xbox
                Toast.makeText(this, "Đang mở $game trên PC…", Toast.LENGTH_SHORT).show()
                hideLibrary()
            })
        }
        if (libraryShown && !below) tiles.getChildAt(maxOf(0, at))?.requestFocus()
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
