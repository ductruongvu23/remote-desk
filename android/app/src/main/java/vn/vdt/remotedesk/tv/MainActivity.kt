package vn.vdt.remotedesk.tv

import android.Manifest
import android.app.Activity
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInstaller
import android.graphics.Typeface
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.input.InputManager
import android.net.Uri
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.text.InputType
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.net.InetSocketAddress
import java.net.Socket

/**
 * Màn đầu cho TV, đi bằng remote, bàn phím hoặc tay cầm (D-pad/cần chọn, A/Enter mở, B/Esc quay lại, Y/Delete quên PC).
 * Cột trái: PC đã lưu (kèm trực tuyến/ngoại tuyến) và PC tìm thấy trong mạng (mDNS _remotedesk._tcp).
 * Cột phải: cập nhật app, kết nối bằng địa chỉ + tài khoản PC (lần đầu), cài đặt.
 * Mở bằng tay cầm (PadReceiver) thì tự vào PC dùng gần nhất nếu PC đó đang bật.
 */
class MainActivity : Activity() {
    companion object { @Volatile var visible = false }

    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private val nsd by lazy { getSystemService(Context.NSD_SERVICE) as NsdManager }
    private val input by lazy { getSystemService(Context.INPUT_SERVICE) as InputManager }
    private val dp by lazy { resources.displayMetrics.density }
    private lateinit var found: LinearLayout
    private lateinit var saved: LinearLayout
    private lateinit var addr: EditText
    private lateinit var user: EditText
    private lateinit var pass: EditText
    private lateinit var padChip: TextView
    private lateinit var update: LinearLayout
    private lateinit var updateText: TextView
    private lateinit var updateBtn: TextView
    private lateinit var settings: LinearLayout
    private var release: Updater.Release? = null
    private var installing = false
    private var discovery: NsdManager.DiscoveryListener? = null
    private var autoConnect = false  // mở bằng tay cầm: vào thẳng PC gần nhất
    private var probeRound = 0
    private val padListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) = showPad()
        override fun onInputDeviceRemoved(id: Int) = showPad()
        override fun onInputDeviceChanged(id: Int) {}
    }

    // ---- màu, kiểu ----
    private val bg = 0xFF0E0E11.toInt()
    private val card = 0xFF1C1C21.toInt()
    private val cardFocus = 0xFF2E2E36.toInt()
    private val blue = 0xFF0A84FF.toInt()
    private val green = 0xFF30D158.toInt()
    private val grey = 0xFF8E8E93.toInt()
    private val white = 0xFFFFFFFF.toInt()

    private fun round(color: Int, r: Float = 18f, stroke: Int = 0) = GradientDrawable().apply {
        cornerRadius = r * dp
        setColor(color)
        if (stroke != 0) setStroke((3 * dp).toInt(), stroke)
    }

    /** Nền đổi khi được chọn: nhìn từ xa trên TV vẫn biết đang ở đâu. */
    private fun focusBg(normal: Int, focused: Int, r: Float = 18f): Drawable = StateListDrawable().apply {
        addState(intArrayOf(android.R.attr.state_focused), round(focused, r, white))
        addState(intArrayOf(android.R.attr.state_pressed), round(focused, r))
        addState(intArrayOf(), round(normal, r))
    }

    private fun focusable(v: View, scale: Float = 1.03f) = v.apply {
        isFocusable = true
        isClickable = true
        setOnFocusChangeListener { x, f -> x.animate().scaleX(if (f) scale else 1f).scaleY(if (f) scale else 1f).setDuration(120).start() }
    }

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        autoConnect = intent.getBooleanExtra("pad", false)
        val p = (32 * dp).toInt()

        // tiêu đề
        val header = LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL }
        header.addView(LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(text("Remote Desk", 34f, white, bold = true))
            addView(text("Điều khiển PC Windows bằng remote, chuột, bàn phím hoặc tay cầm  ·  v${Updater.current(this@MainActivity)}", 15f, grey))
        }, LinearLayout.LayoutParams(0, -2, 1f))
        padChip = text("", 15f, white).apply {
            setPadding((14 * dp).toInt(), (8 * dp).toInt(), (14 * dp).toInt(), (8 * dp).toInt())
        }
        header.addView(padChip)

        // cột trái: máy tính
        val left = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        left.addView(section("Máy tính đã lưu"))
        saved = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        left.addView(saved)
        left.addView(section("Tìm thấy trong mạng"))
        found = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        left.addView(found)

        // cột phải: cập nhật, kết nối bằng địa chỉ, cài đặt
        val right = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        update = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = round(0xFF0B2A4A.toInt())
            setPadding((20 * dp).toInt(), (16 * dp).toInt(), (20 * dp).toInt(), (16 * dp).toInt())
            visibility = View.GONE
        }
        updateText = text("", 17f, white)
        updateBtn = pill("Cập nhật ngay", blue) { installUpdate() }
        update.addView(updateText)
        update.addView(updateBtn, LinearLayout.LayoutParams(-2, -2).apply { topMargin = (10 * dp).toInt() })
        right.addView(update, LinearLayout.LayoutParams(-1, -2).apply { topMargin = (12 * dp).toInt() })

        right.addView(section("Kết nối bằng địa chỉ"))
        val form = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = round(card)
            setPadding((20 * dp).toInt(), (12 * dp).toInt(), (20 * dp).toInt(), (20 * dp).toInt())
        }
        addr = field("IP hoặc tên miền của PC, ví dụ 192.168.1.6", InputType.TYPE_TEXT_VARIATION_URI)
        user = field("Tên đăng nhập (tài khoản tạo trên PC)", InputType.TYPE_TEXT_VARIATION_NORMAL)
        pass = field("Mật khẩu (chỉ cần lần đầu)", InputType.TYPE_TEXT_VARIATION_PASSWORD).apply {
            imeOptions = EditorInfo.IME_ACTION_GO
            setOnEditorActionListener { _, _, _ -> open(addr.text.toString()); true }
        }
        listOf(addr, user, pass).forEach { form.addView(it, LinearLayout.LayoutParams(-1, -2).apply { topMargin = (8 * dp).toInt() }) }
        form.addView(pill("Kết nối", blue) { open(addr.text.toString()) }, LinearLayout.LayoutParams(-2, -2).apply { topMargin = (14 * dp).toInt() })
        right.addView(form)

        right.addView(section("Cài đặt"))
        settings = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        right.addView(settings)
        fillSettings()

        val cols = LinearLayout(this)
        cols.addView(left, LinearLayout.LayoutParams(0, -2, 1.15f).apply { rightMargin = p })
        cols.addView(right, LinearLayout.LayoutParams(0, -2, 1f))

        val page = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(p * 2, p, p * 2, p)
            addView(header)
            addView(cols, LinearLayout.LayoutParams(-1, -2).apply { topMargin = (8 * dp).toInt() })
            addView(text("D-pad hoặc cần: chọn   ·   A / Enter: mở   ·   B / Esc: quay lại   ·   Y / Delete hoặc giữ lâu: quên PC   ·   " +
                "Trong lúc điều khiển, nút Quay lại hoặc Select + Start mở menu", 14f, grey, top = 28))
        }
        setContentView(ScrollView(this).apply {
            setBackgroundColor(bg)
            isFillViewport = true
            addView(page)
        })
    }

    override fun onNewIntent(i: Intent) {
        super.onNewIntent(i)
        if (i.action == Updater.ACTION_DONE) return installResult(i)
        if (i.getBooleanExtra("pad", false)) { autoConnect = true; showSaved() }
    }

    override fun onResume() {
        super.onResume()
        visible = true
        input.registerInputDeviceListener(padListener, null)
        showPad()
        showSaved()
        fillSettings()  // quay lại từ màn cấp quyền
        found.removeAllViews()
        found.addView(note("Đang tìm PC có mở Remote Desk…"))
        discovery = object : NsdManager.DiscoveryListener {
            override fun onServiceFound(s: NsdServiceInfo) { runOnUiThread { addFound(s) } }
            override fun onServiceLost(s: NsdServiceInfo) {
                runOnUiThread { found.findViewWithTag<View>("nsd:" + s.serviceName)?.let(found::removeView) }
            }
            override fun onDiscoveryStarted(t: String) {}
            override fun onDiscoveryStopped(t: String) {}
            override fun onStartDiscoveryFailed(t: String, e: Int) {}
            override fun onStopDiscoveryFailed(t: String, e: Int) {}
        }
        nsd.discoverServices("_remotedesk._tcp", NsdManager.PROTOCOL_DNS_SD, discovery)
        if (System.currentTimeMillis() - prefs.getLong("updAt", 0) > 6 * 3600_000L || release != null) checkUpdate(false)
    }

    override fun onPause() {
        visible = false
        input.unregisterInputDeviceListener(padListener)
        discovery?.let { runCatching { nsd.stopServiceDiscovery(it) } }
        discovery = null
        super.onPause()
    }

    // ---- danh sách PC ----

    private fun addFound(s: NsdServiceInfo) {
        if (found.findViewWithTag<View>("nsd:" + s.serviceName) != null) return  // mỗi card mạng báo một lần: không lặp
        if ((found.getChildAt(0)?.tag as? String)?.startsWith("nsd:") != true) found.removeAllViews()
        found.addView(pcCard(s.serviceName, "Trong mạng · chọn để kết nối", green, {
            @Suppress("DEPRECATION")
            nsd.resolveService(s, object : NsdManager.ResolveListener {
                override fun onServiceResolved(r: NsdServiceInfo) { runOnUiThread { open("${r.host.hostAddress}:${r.port}") } }
                override fun onResolveFailed(r: NsdServiceInfo, e: Int) {
                    runOnUiThread { toast("Không lấy được địa chỉ PC này. Nhập IP ở ô bên phải.") }
                }
            })
        }, null).apply { tag = "nsd:" + s.serviceName })
    }

    private fun showPad() {
        val p = PadReceiver.pads()
        padChip.text = if (p.isEmpty()) "Chưa có tay cầm" else "● Tay cầm: ${p[0].name}"
        padChip.setTextColor(if (p.isEmpty()) grey else green)
        padChip.background = round(if (p.isEmpty()) card else 0xFF12321C.toInt(), 30f)
    }

    private fun showSaved() {
        saved.removeAllViews()
        val round = ++probeRound
        var focusedPad = false
        val hosts = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() }
        if (hosts.isEmpty()) saved.addView(note("Chưa có. Chọn PC tìm thấy trong mạng, hoặc nhập địa chỉ ở bên phải."))
        for ((idx, h) in hosts.withIndex()) {
            val forget = {  // hỏi trước: quên là phải nhập lại mật khẩu bằng remote
                android.app.AlertDialog.Builder(this).setTitle("Quên $h?")
                    .setMessage("Lần sau kết nối PC này phải nhập lại tài khoản.")
                    .setPositiveButton("Quên") { _, _ ->
                        prefs.edit().putString("hosts", hosts.filter { it != h }.joinToString("\n")).remove("tok:$h").remove("pin:$h").apply()
                        toast("Đã quên $h")
                        showSaved()
                    }
                    .setNegativeButton("Huỷ", null).show()
                Unit
            }
            val c = pcCard(h, "Đang kiểm tra…", grey, { open(h) }, forget)
            saved.addView(c)
            Thread {  // mở thử cổng của PC: thông là app trên PC đang chạy
                val up = Proto.hostPort(h)?.let { (host, port) ->
                    runCatching { Socket().use { it.connect(InetSocketAddress(host, port), 2000) } }.isSuccess
                } ?: false
                runOnUiThread {
                    if (round != probeRound) return@runOnUiThread
                    setStatus(c, if (up) "● Trực tuyến" else "○ Ngoại tuyến", if (up) green else grey)
                    if (up && autoConnect && idx == 0 && prefs.getString("tok:$h", null) != null) {
                        autoConnect = false
                        return@runOnUiThread open(h)
                    }
                    if (up && !focusedPad && PadReceiver.pads().isNotEmpty()) { focusedPad = true; c.requestFocus() }
                }
            }.start()
        }
        if (autoConnect && hosts.isEmpty()) autoConnect = false
        if (hosts.isNotEmpty() && currentFocus == null) saved.getChildAt(0)?.requestFocus()
    }

    /** Thẻ PC: ô biểu tượng, tên, trạng thái. Y/Delete hoặc giữ lâu để quên (chỉ PC đã lưu). */
    private fun pcCard(name: String, sub: String, subColor: Int, onClick: () -> Unit, forget: (() -> Unit)?): LinearLayout {
        val icon = text("PC", 18f, white, bold = true).apply {
            gravity = Gravity.CENTER
            background = round(blue, 14f)
        }
        val lines = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(text(name, 21f, white, bold = true))
            addView(text(sub, 15f, subColor, top = 2).apply { tag = "sub" })
        }
        return LinearLayout(this).apply {
            tag = "pc"
            gravity = Gravity.CENTER_VERTICAL
            background = focusBg(card, cardFocus)
            setPadding((16 * dp).toInt(), (14 * dp).toInt(), (16 * dp).toInt(), (14 * dp).toInt())
            addView(icon, LinearLayout.LayoutParams((52 * dp).toInt(), (52 * dp).toInt()).apply { rightMargin = (16 * dp).toInt() })
            addView(lines, LinearLayout.LayoutParams(0, -2, 1f))
            focusable(this)
            setOnClickListener { onClick() }
            if (forget != null) {
                setOnLongClickListener { forget(); true }
                setOnKeyListener { _, k, e ->
                    val del = k == KeyEvent.KEYCODE_BUTTON_Y || k == KeyEvent.KEYCODE_DEL || k == KeyEvent.KEYCODE_FORWARD_DEL
                    if (del && e.action == KeyEvent.ACTION_UP) forget()
                    del
                }
            }
            layoutParams = LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = (10 * dp).toInt() }
        }
    }

    private fun setStatus(c: View, s: String, color: Int) {
        c.findViewWithTag<TextView>("sub")?.apply { text = s; setTextColor(color) }
    }

    // ---- cài đặt ----

    private fun fillSettings() {
        val focused = settings.indexOfChild(settings.findFocus())
        settings.removeAllViews()
        val auto = prefs.getBoolean("autoOpen", true)
        val onOff = { k: String -> if (prefs.getBoolean(k, false)) "Bật" else "Tắt" }
        val flip = { k: String -> prefs.edit().putBoolean(k, !prefs.getBoolean(k, false)).apply() }
        val rows = listOf<Pair<Triple<String, String, String>, () -> Unit>>(
            Triple("TV làm màn hình thứ 2 của PC", "Cần driver màn hình ảo trên PC", onOff("disp2")) to { flip("disp2") },
            Triple("Khớp độ phân giải PC với TV", "Nét nhất: PC tạm đổi độ phân giải trong lúc điều khiển", onOff("match")) to { flip("match") },
            Triple("Tự mở khi bật tay cầm", if (auto && !canAutoOpen()) "Cần cấp quyền \"Hiển thị trên ứng dụng khác\"" else "Bật hoặc cắm tay cầm là mở Remote Desk",
                if (auto) "Bật" else "Tắt") to { toggleAutoOpen() },
            Triple("Kiểm tra cập nhật", "Đang dùng v${Updater.current(this)}", "Kiểm tra") to { checkUpdate(true) },
        )
        for ((t, act) in rows) {
            val (title, sub, value) = t
            settings.addView(LinearLayout(this).apply {
                gravity = Gravity.CENTER_VERTICAL
                background = focusBg(card, cardFocus)
                setPadding((20 * dp).toInt(), (12 * dp).toInt(), (16 * dp).toInt(), (12 * dp).toInt())
                addView(LinearLayout(context).apply {
                    orientation = LinearLayout.VERTICAL
                    addView(text(title, 18f, white))
                    addView(text(sub, 14f, grey, top = 2))
                }, LinearLayout.LayoutParams(0, -2, 1f))
                addView(text(value, 15f, if (value == "Bật") green else white, bold = true).apply {
                    setPadding((14 * dp).toInt(), (6 * dp).toInt(), (14 * dp).toInt(), (6 * dp).toInt())
                    background = round(if (value == "Bật") 0xFF12321C.toInt() else 0xFF2C2C30.toInt(), 30f)
                })
                focusable(this, 1.02f)
                setOnClickListener { act(); fillSettings() }
            }, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = (8 * dp).toInt() })
        }
        if (focused >= 0) settings.getChildAt(focused)?.requestFocus()
    }

    private fun canAutoOpen() = Build.VERSION.SDK_INT < 29 || Settings.canDrawOverlays(this)

    private fun toggleAutoOpen() {
        val on = !prefs.getBoolean("autoOpen", true)
        prefs.edit().putBoolean("autoOpen", on).apply()
        if (!on) return
        if (Build.VERSION.SDK_INT >= 31) requestPermissions(arrayOf(Manifest.permission.BLUETOOTH_CONNECT), 1)  // nghe tay cầm Bluetooth nối lại
        if (!canAutoOpen()) try {
            startActivity(Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, Uri.parse("package:$packageName")))
        } catch (e: ActivityNotFoundException) {
            toast("TV này không có màn cấp quyền. Dùng máy tính: adb shell appops set $packageName SYSTEM_ALERT_WINDOW allow")
        }
    }

    // ---- cập nhật ----

    private fun checkUpdate(manual: Boolean) {
        if (manual) toast("Đang kiểm tra bản mới…")
        Thread {
            val r = runCatching { Updater.check(this) }
            runOnUiThread {
                r.onSuccess { rel ->
                    prefs.edit().putLong("updAt", System.currentTimeMillis()).apply()
                    release = rel
                    if (rel == null) { update.visibility = View.GONE; if (manual) toast("Đang dùng bản mới nhất (v${Updater.current(this)})") }
                    else if (!installing) {
                        update.visibility = View.VISIBLE
                        updateText.text = "Có bản mới ${rel.tag} (đang dùng v${Updater.current(this)})"
                        updateBtn.text = "Cập nhật ngay"
                        if (manual) updateBtn.requestFocus()
                    }
                }.onFailure { if (manual) toast("Không kiểm tra được: ${it.message}") }
            }
        }.start()
    }

    private fun installUpdate() {
        val r = release ?: return
        if (installing) return
        if (!packageManager.canRequestPackageInstalls()) {
            toast("Cho phép Remote Desk cài ứng dụng, rồi quay lại bấm Cập nhật ngay")
            runCatching { startActivity(Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:$packageName"))) }
            return
        }
        installing = true
        updateBtn.text = "Đang tải…"
        Thread {
            val res = runCatching { Updater.install(this, r) { pct -> runOnUiThread { updateBtn.text = if (pct >= 0) "Đang tải $pct%" else "Đang tải…" } } }
            runOnUiThread {
                res.onSuccess { updateBtn.text = "Đang cài…" }.onFailure {
                    installing = false
                    updateBtn.text = "Thử lại"
                    toast("Cập nhật lỗi: ${it.message}")
                }
            }
        }.start()
    }

    private fun installResult(i: Intent) {
        val st = i.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE)
        when (st) {
            PackageInstaller.STATUS_PENDING_USER_ACTION -> {  // Android hỏi xác nhận cài
                @Suppress("DEPRECATION")
                (i.getParcelableExtra<Intent>(Intent.EXTRA_INTENT))?.let { startActivity(it.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) }
            }
            PackageInstaller.STATUS_SUCCESS -> Unit
            else -> {
                installing = false
                updateBtn.text = "Thử lại"
                val msg = i.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE) ?: ""
                val sig = st == PackageInstaller.STATUS_FAILURE_CONFLICT || msg.contains("signature", true) || msg.contains("INCOMPATIBLE", true)
                toast(if (sig) "Bản đang cài ký khoá khác (bản trước v1.6). Gỡ Remote Desk một lần rồi cài APK mới, từ đó cập nhật trong app được."
                      else "Không cài được: $msg")
            }
        }
    }

    // ---- kết nối ----

    /** Có khoá thiết bị thì vào thẳng; chưa có thì cần tài khoản của PC. */
    private fun open(raw: String) {
        val a = Proto.normalize(raw)
        if (a.isEmpty()) { addr.requestFocus(); return toast("Nhập địa chỉ PC") }
        if (prefs.getString("tok:$a", null) == null && pass.text.isEmpty()) {
            addr.setText(a)
            user.requestFocus()
            return toast("Lần đầu kết nối PC này: nhập tài khoản tạo trên cửa sổ Remote Desk ở PC rồi bấm Kết nối")
        }
        startActivity(Intent(this, StreamActivity::class.java).putExtra("addr", a)
            .putExtra("user", user.text.toString().trim()).putExtra("pass", pass.text.toString()))
        pass.setText("")
    }

    // ---- view nhỏ ----

    private fun toast(m: String) = Toast.makeText(this, m, Toast.LENGTH_LONG).show()

    private fun text(s: String, size: Float, color: Int, top: Int = 0, bold: Boolean = false) = TextView(this).apply {
        text = s
        textSize = size
        setTextColor(color)
        if (bold) typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        setPadding(0, (top * dp).toInt(), 0, 0)
    }

    private fun section(s: String) = text(s.uppercase(), 14f, grey, bold = true).apply {
        letterSpacing = 0.08f
        setPadding(0, (24 * dp).toInt(), 0, (10 * dp).toInt())
    }

    private fun note(s: String) = text(s, 16f, grey).apply {
        background = round(card)
        setPadding((20 * dp).toInt(), (16 * dp).toInt(), (20 * dp).toInt(), (16 * dp).toInt())
    }

    private fun pill(label: String, color: Int, onClick: () -> Unit) = text(label, 18f, white, bold = true).apply {
        gravity = Gravity.CENTER
        background = focusBg(color, color, 30f)
        setPadding((28 * dp).toInt(), (12 * dp).toInt(), (28 * dp).toInt(), (12 * dp).toInt())
        focusable(this, 1.05f)
        setOnClickListener { onClick() }
    }

    private fun field(hint: String, variation: Int) = EditText(this).apply {
        this.hint = hint
        textSize = 18f
        setSingleLine()
        inputType = InputType.TYPE_CLASS_TEXT or variation
        setTextColor(white)
        setHintTextColor(grey)
        background = StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_focused), round(0xFF2C2C30.toInt(), 12f, blue))
            addState(intArrayOf(), round(0xFF2C2C30.toInt(), 12f))
        }
        setPadding((16 * dp).toInt(), (12 * dp).toInt(), (16 * dp).toInt(), (12 * dp).toInt())
    }
}
