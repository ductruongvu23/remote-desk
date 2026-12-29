package vn.vdt.remotedesk.tv

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInstaller
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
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
import android.view.ViewGroup
import android.view.Window
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.net.InetSocketAddress
import java.net.Socket

/**
 * Màn đầu cho TV: mỗi PC là một màn hình mang hình nền của nó, máy đang chọn phủ kín màn. PC đã lưu và PC vừa thấy trong mạng
 * (mDNS _remotedesk._tcp) nằm chung một hàng, sau cùng là Thêm PC và Cài đặt. Đi bằng remote, bàn phím hoặc tay cầm: trái phải để
 * chọn, OK/A/Enter để vào, giữ OK hoặc Y/Delete để quên PC.
 * Mở bằng tay cầm (PadReceiver) thì tự vào PC dùng gần nhất nếu PC đó đang bật.
 */
class MainActivity : Activity() {
    companion object {
        @Volatile var visible = false
        private const val WIDE = 184  // bề ngang màn hình của một PC, dp
    }

    /** Đã lưu thì có địa chỉ; mới thấy trong mạng thì có nsd. on: đang bật, null là chưa biết. */
    private class Pc(val name: String, val addr: String?, val nsd: NsdServiceInfo?, var on: Boolean?, var pic: Bitmap?) {
        val key get() = addr ?: "nsd:$name"
        lateinit var screen: Screen
    }

    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private val nsd by lazy { getSystemService(Context.NSD_SERVICE) as NsdManager }
    private val input by lazy { getSystemService(Context.INPUT_SERVICE) as InputManager }
    private lateinit var stage: Stage
    private lateinit var padText: TextView
    private lateinit var row: LinearLayout
    private var pcs = listOf<Pc>()
    private val lan = LinkedHashMap<String, NsdServiceInfo>()  // PC đang thấy trong mạng, theo tên
    private var chosen = ""  // khoá của ô đang chọn
    private var describe = {}  // viết lại tên, trạng thái, hình nền của ô đang chọn
    private var settings: LinearLayout? = null  // danh sách trong tấm Cài đặt đang mở
    private var settingsSheet: Dialog? = null
    private var release: Updater.Release? = null
    private var progress: String? = null  // đang tải, đang cài bản mới
    private var updateBox: TextView? = null
    private var discovery: NsdManager.DiscoveryListener? = null
    private var autoConnect = false  // mở bằng tay cầm: vào thẳng PC gần nhất
    private val padListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) = showPad()
        override fun onInputDeviceRemoved(id: Int) = showPad()
        override fun onInputDeviceChanged(id: Int) {}
    }
    private val probing = object : Runnable {
        override fun run() { probe(); stage.postDelayed(this, 15_000) }
    }

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        autoConnect = intent.getBooleanExtra("pad", false)
        stage = Stage(this)
        padText = label("", 15f, SLATE)
        row = LinearLayout(this).apply {
            gravity = Gravity.BOTTOM
            clipChildren = false
            clipToPadding = false
            setPadding(dp(47), dp(28), dp(52), dp(24))  // ô đang chọn lớn lên phía trên
        }
        setContentView(FrameLayout(this).apply {
            addView(stage, FrameLayout.LayoutParams(-1, -1))
            addView(padText, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.END).apply { topMargin = dp(28); rightMargin = dp(52) })
            addView(scroller(row), FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM))
        })
    }

    override fun onNewIntent(i: Intent) {
        super.onNewIntent(i)
        if (i.action == Updater.ACTION_DONE) return installResult(i)
        if (i.getBooleanExtra("pad", false)) { autoConnect = true; probe() }
    }

    override fun onResume() {
        super.onResume()
        visible = true
        input.registerInputDeviceListener(padListener, null)
        lan.clear()
        hosts().firstOrNull()?.let { if (it != pcs.firstOrNull()?.addr) chosen = it }  // vừa vào một PC khác rồi quay về: chọn PC đó
        fillRow()
        showPad()
        settings?.let(::fillSettings)  // quay lại từ màn cấp quyền
        discovery = object : NsdManager.DiscoveryListener {
            override fun onServiceFound(s: NsdServiceInfo) { runOnUiThread { if (lan.put(s.serviceName, s) == null) fillRow() } }  // mỗi card mạng báo một lần
            override fun onServiceLost(s: NsdServiceInfo) { runOnUiThread { if (lan.remove(s.serviceName) != null) fillRow() } }
            override fun onDiscoveryStarted(t: String) {}
            override fun onDiscoveryStopped(t: String) {}
            override fun onStartDiscoveryFailed(t: String, e: Int) {}
            override fun onStopDiscoveryFailed(t: String, e: Int) {}
        }
        nsd.discoverServices("_remotedesk._tcp", NsdManager.PROTOCOL_DNS_SD, discovery)
        stage.post(probing)
        if (System.currentTimeMillis() - prefs.getLong("updAt", 0) > 6 * 3600_000L || release != null) checkUpdate(false)
    }

    override fun onPause() {
        visible = false
        stage.removeCallbacks(probing)
        input.unregisterInputDeviceListener(padListener)
        discovery?.let { runCatching { nsd.stopServiceDiscovery(it) } }
        discovery = null
        super.onPause()
    }

    // ---- hàng máy ----

    private fun hosts() = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() }

    private fun fillRow() {
        val keep = chosen
        val old = pcs.associateBy { it.key }
        val saved = hosts().map { a ->
            val name = prefs.getString("name:$a", null) ?: a
            Pc(name, a, null, if (name in lan) true else old[a]?.on, old[a]?.pic)
        }
        // PC đã lưu mà đang thấy trong mạng thì vẫn là một ô: gộp theo tên máy
        pcs = saved + lan.values.filter { s -> saved.none { it.name == s.serviceName } }.map { Pc(it.serviceName, null, it, true, null) }

        row.removeAllViews()
        if (pcs.isEmpty()) stage.bare()
        for (pc in pcs) {
            pc.screen = Screen(this, WIDE)
            val t = add(pc.key, pc.screen, WIDE, pc.name, { showPc(pc) }) { open(pc) }
            if (pc.addr != null) {
                t.setOnLongClickListener { forget(pc); true }
                t.setOnKeyListener { _, k, e ->
                    val del = k == KeyEvent.KEYCODE_BUTTON_Y || k == KeyEvent.KEYCODE_DEL || k == KeyEvent.KEYCODE_FORWARD_DEL
                    if (del && e.action == KeyEvent.ACTION_UP) forget(pc)
                    del
                }
            }
            paint(pc)
        }
        updateBox = null
        release?.let { r ->
            updateBox = action("update", progress ?: "Cập nhật", ACTION, "Có bản mới ${r.tag}",
                "Đang dùng v${Updater.current(this)}. Bấm ${ok()} để tải và cài bản mới.") { installUpdate() }
        }
        val none = pcs.isEmpty()
        action("add", "Thêm PC", 0x26FFFFFF, if (none) "Chưa có PC nào" else "Thêm PC",
            if (none) "Mở Remote Desk trên PC cùng mạng, PC đó sẽ tự hiện ở đây. PC ở mạng khác thì bấm ${ok()} để nhập địa chỉ."
            else "Nhập địa chỉ và tài khoản của PC ở mạng khác.") { login(null, null) }
        action("settings", "Cài đặt", 0x26FFFFFF, "Cài đặt", "Màn hình phụ, độ phân giải, tự mở bằng tay cầm, cập nhật.") { openSettings() }
        val at = row.findViewWithTag<View>(keep) ?: row.getChildAt(0)
        if (!at.requestFocus()) describe()  // màn cảm ứng: không ô nào được chọn
    }

    private fun action(key: String, name: String, color: Int, title: String, note: String, click: () -> Unit): TextView {
        val b = label(name, 16f).apply { gravity = Gravity.CENTER; background = box(color, 9) }
        add(key, b, 128, "", { stage.say(title, note, null) }, click)
        return b
    }

    /** show: phần trên của màn nói gì khi ô này được chọn. */
    private fun add(key: String, face: View, w: Int, name: String, show: () -> Unit, click: () -> Unit): View {
        if (row.childCount == 0) describe = show
        val t = tile(face, w, Screen.tall(WIDE), name, { chosen = key; describe = show; show() }, click)
        t.tag = key
        row.addView(t, lp(-2, -2) { rightMargin = dp(14) })
        return t
    }

    private fun ok() = if (PadReceiver.pads().isEmpty()) "OK" else "A"  // tên nút để vào: remote hay tay cầm

    private fun showPc(pc: Pc) {
        stage.say(pc.name, when {
            pc.on == null -> "Đang kiểm tra…"
            pc.on == false -> "Đang tắt hoặc mất mạng. Giữ ${ok()} để quên máy này."
            pc.addr == null || prefs.getString("tok:${pc.addr}", null) == null -> "Đang bật. Bấm ${ok()} để đăng nhập."
            else -> "Đang bật. Bấm ${ok()} để vào."
        }, pc.on == true)
        stage.wall(pc.key to pc.pic, { Walls.drawable(this, pc.pic, pc.name) }, pc.on != false)
    }

    private fun paint(pc: Pc) {
        pc.screen.show(Walls.drawable(this, pc.pic, pc.name), pc.on != false)
        if (chosen == pc.key) describe()
    }

    /** Mở thử cổng của từng PC đã lưu: thông là Remote Desk trên PC đang chạy. PC đang bật thì hỏi luôn hình nền. */
    private fun probe() {
        for ((i, a) in hosts().withIndex()) Thread {
            fun set(f: (Pc) -> Unit) = runOnUiThread { pcs.find { it.addr == a }?.let { f(it); paint(it) } }  // hàng có thể vừa dựng lại
            if (pcs.find { it.addr == a }?.pic == null) Walls.cached(this, a)?.let { p -> set { it.pic = p } }
            val up = Proto.hostPort(a)?.let { (host, port) ->
                runCatching { Socket().use { it.connect(InetSocketAddress(host, port), 2000) } }.isSuccess
            } ?: false
            set { it.on = up }
            if (up && i == 0) runOnUiThread {
                if (visible && autoConnect && prefs.getString("tok:$a", null) != null) { autoConnect = false; stream(a, prefs.getString("name:$a", null) ?: a) }
            }
            if (up) { val p = Walls.fetch(this, prefs, a); set { if (p != null) it.pic = p } }
        }.start()
        if (hosts().isEmpty()) autoConnect = false
    }

    private fun showPad() {
        padText.text = PadReceiver.pads().firstOrNull()?.let { "Tay cầm: ${it.name}" } ?: "Chưa có tay cầm"
        describe()  // "Bấm OK" hay "Bấm A"
    }

    private fun forget(pc: Pc) {  // hỏi trước: quên là phải nhập lại mật khẩu bằng remote
        val a = pc.addr!!
        AlertDialog.Builder(this).setTitle("Quên ${pc.name}?")
            .setMessage("Lần sau vào PC này phải nhập lại tài khoản.")
            .setPositiveButton("Quên") { _, _ ->
                prefs.edit().putString("hosts", hosts().filter { it != a }.joinToString("\n")).remove("tok:$a").remove("pin:$a").remove("name:$a").apply()
                Walls.forget(this, a)
                fillRow()
            }
            .setNegativeButton("Huỷ", null).show()
    }

    // ---- vào PC ----

    /** Có khoá thiết bị thì vào thẳng; chưa có thì hỏi tài khoản của PC. */
    private fun open(pc: Pc) {
        val a = pc.addr
        if (a != null) return if (prefs.getString("tok:$a", null) != null) stream(a, pc.name) else login(pc.name, a)
        @Suppress("DEPRECATION")
        nsd.resolveService(pc.nsd!!, object : NsdManager.ResolveListener {
            override fun onServiceResolved(r: NsdServiceInfo) {
                runOnUiThread {
                    val to = "${r.host.hostAddress}:${r.port}"
                    if (prefs.getString("tok:$to", null) != null) stream(to, pc.name) else login(pc.name, to)
                }
            }
            override fun onResolveFailed(r: NsdServiceInfo, e: Int) { runOnUiThread { toast("Không lấy được địa chỉ của ${pc.name}. Chọn Thêm PC rồi nhập IP.") } }
        })
    }

    @Suppress("DEPRECATION")
    private fun stream(a: String, name: String, user: String = "", pass: String = "") {
        Walls.again(a)  // lúc quay lại hỏi hình nền mới
        startActivity(Intent(this, StreamActivity::class.java).putExtra("addr", a).putExtra("name", name).putExtra("user", user).putExtra("pass", pass))
        overridePendingTransition(0, 0)  // màn kế mở đầu bằng đúng hình nền và tên này
    }

    /** name, a: PC đã biết. Để trống cả hai: thêm PC bằng địa chỉ. */
    private fun login(name: String?, a: String?) {
        sheet(if (name != null) "Đăng nhập vào $name" else "Thêm PC", "Dùng tài khoản tạo trong app Remote Desk trên PC đó. Chỉ cần nhập lần đầu.") { d ->
            val addr = if (a == null) field("Địa chỉ, ví dụ 192.168.1.6", InputType.TYPE_TEXT_VARIATION_URI) else null
            val user = field("Tên đăng nhập", InputType.TYPE_TEXT_VARIATION_NORMAL)
            val pass = field("Mật khẩu", InputType.TYPE_TEXT_VARIATION_PASSWORD)
            val err = label("", 15f, WARN).apply { visibility = View.GONE }
            val go = {
                val to = a ?: Proto.normalize(addr!!.text.toString())
                val known = to.isNotEmpty() && prefs.getString("tok:$to", null) != null
                val bad = when {
                    to.isEmpty() -> "Nhập địa chỉ của PC, xem dưới tên máy trong app Remote Desk trên PC đó."
                    !known && (user.text.isBlank() || pass.text.isEmpty()) -> "Nhập cả tên và mật khẩu."
                    else -> null
                }
                if (bad != null) { err.text = bad; err.visibility = View.VISIBLE }
                else { d.dismiss(); stream(to, name ?: to, user.text.toString().trim(), pass.text.toString()) }
            }
            pass.imeOptions = EditorInfo.IME_ACTION_GO
            pass.setOnEditorActionListener { _, _, _ -> go(); true }
            addView(err)  // ở trên các ô: dưới kia đang bị bàn phím của TV che
            listOfNotNull(addr, user, pass).forEach { addView(it, lp(-1, -2) { topMargin = dp(10) }) }
            addView(label("Vào máy", 17f, Color.WHITE, bold = true).apply {
                gravity = Gravity.CENTER
                background = focusBox(ACTION)
                isFocusable = true
                isClickable = true
                setPadding(dp(28), dp(12), dp(28), dp(12))
                setOnClickListener { go() }
            }, lp(-2, -2) { topMargin = dp(18) })
        }
    }

    /** Tấm bên phải (đăng nhập, cài đặt): là một Dialog nên con trỏ ở trong tấm, nút Quay lại thì đóng. */
    private fun sheet(title: String, note: String, fill: LinearLayout.(Dialog) -> Unit) = Dialog(this).apply {
        val d = this
        val scroll = ScrollView(context)
        requestWindowFeature(Window.FEATURE_NO_TITLE)
        setContentView(scroll.apply {
            isFillViewport = true
            addView(LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(32), dp(36), dp(32), dp(28))
                clipToPadding = false  // hàng cài đặt rộng hơn chữ 14 dp mỗi bên: khung chọn không bị cụt
                addView(this@MainActivity.label(title, 26f, bold = true))
                addView(this@MainActivity.label(note, 15f, SLATE), lp(-1, -2) { topMargin = dp(6); bottomMargin = dp(12) })
                fill(d)
            })
        })
        window!!.apply {
            setBackgroundDrawable(ColorDrawable(DESK))
            setGravity(Gravity.END)
            setDimAmount(.5f)
            @Suppress("DEPRECATION")
            setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE or  // bàn phím của TV che nửa dưới: ô đang gõ vẫn thấy
                WindowManager.LayoutParams.SOFT_INPUT_STATE_HIDDEN)  // bấm OK ở ô nào mới mở bàn phím
        }
        show()
        window!!.setLayout(dp(420), ViewGroup.LayoutParams.MATCH_PARENT)
        scroll.post { scroll.getFocusables(View.FOCUS_DOWN).find { it !== scroll }?.requestFocus() }  // không thì con trỏ nằm ở khung cuộn, không thấy đâu
    }

    // ---- cài đặt ----

    private fun openSettings() {
        settingsSheet = sheet("Cài đặt", "Remote Desk v${Updater.current(this)}") { d ->
            val list = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
            addView(list, lp(-1, -2) { leftMargin = -dp(14); rightMargin = -dp(14) })
            settings = list
            fillSettings(list)
            d.setOnDismissListener { settings = null; settingsSheet = null }
        }
    }

    private fun fillSettings(list: LinearLayout) {
        val at = list.indexOfChild(list.focusedChild)
        list.removeAllViews()
        val auto = prefs.getBoolean("autoOpen", true)
        fun add(title: String, note: String, value: String, act: () -> Unit) = list.addView(LinearLayout(this).apply {
            gravity = Gravity.CENTER_VERTICAL
            background = focusBox(0)
            setPadding(dp(14), dp(11), dp(14), dp(11))
            addView(LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                addView(this@MainActivity.label(title, 17f))
                addView(this@MainActivity.label(note, 14f, SLATE))
            }, lp(0, -2, 1f))
            addView(this@MainActivity.label(value, 16f, if (value == "Bật") LED else SLATE, bold = true), lp(-2, -2) { leftMargin = dp(14) })
            isFocusable = true
            isClickable = true
            setOnClickListener { act(); settings?.let(::fillSettings) }
        }, lp(-1, -2) { bottomMargin = dp(4) })
        fun flip(key: String, title: String, note: String) = prefs.getBoolean(key, false).let { on ->
            add(title, note, if (on) "Bật" else "Tắt") { prefs.edit().putBoolean(key, !on).apply() }
        }
        flip("disp2", "TV làm màn hình thứ 2 của PC", "PC cần có driver màn hình ảo")
        flip("match", "Khớp độ phân giải PC với TV", "Nét nhất: PC tạm đổi độ phân giải trong lúc điều khiển")
        add("Tự mở khi bật tay cầm", if (auto && !canAutoOpen()) "Cần cấp quyền \"Hiển thị trên ứng dụng khác\"" else "Bật hoặc cắm tay cầm là mở Remote Desk",
            if (auto) "Bật" else "Tắt") { toggleAutoOpen() }
        add("Kiểm tra cập nhật", "Tải và cài ngay trong app", "") { checkUpdate(true) }
        if (at >= 0) list.getChildAt(at)?.requestFocus()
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
                    val news = rel?.tag != release?.tag
                    release = rel
                    if (manual && rel == null) toast("Đang dùng bản mới nhất (v${Updater.current(this)})")
                    if (manual && rel != null) { settingsSheet?.dismiss(); chosen = "update" }  // đưa tới thẳng ô Cập nhật
                    if (news || (manual && rel != null)) fillRow()
                }.onFailure { if (manual) toast("Không kiểm tra được: ${it.message}") }
            }
        }.start()
    }

    private fun step(s: String?) { progress = s; updateBox?.text = s ?: "Cập nhật" }

    private fun installUpdate() {
        val r = release ?: return
        if (progress != null) return
        if (!packageManager.canRequestPackageInstalls()) {
            toast("Cho phép Remote Desk cài ứng dụng, rồi quay lại bấm Cập nhật")
            runCatching { startActivity(Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:$packageName"))) }
            return
        }
        step("Đang tải…")
        Thread {
            val res = runCatching { Updater.install(this, r) { pct -> runOnUiThread { step(if (pct >= 0) "Đang tải $pct%" else "Đang tải…") } } }
            runOnUiThread {
                res.onSuccess { step("Đang cài…") }.onFailure {
                    step(null)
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
                step(null)
                val msg = i.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE) ?: ""
                val sig = st == PackageInstaller.STATUS_FAILURE_CONFLICT || msg.contains("signature", true) || msg.contains("INCOMPATIBLE", true)
                toast(if (sig) "Bản đang cài ký khoá khác (bản trước v1.6). Gỡ Remote Desk một lần rồi cài APK mới, từ đó cập nhật trong app được."
                      else "Không cài được: $msg")
            }
        }
    }

    // ---- view nhỏ ----

    private fun toast(m: String) = Toast.makeText(this, m, Toast.LENGTH_LONG).show()

    private fun field(hint: String, variation: Int) = EditText(this).apply {
        this.hint = hint
        textSize = 17f
        setSingleLine()
        inputType = InputType.TYPE_CLASS_TEXT or variation
        typeface = Typeface.DEFAULT  // ô mật khẩu tự đổi sang chữ máy đánh chữ
        setTextColor(INK)
        setHintTextColor(LED_OFF)
        background = focusBox(BTN)
        setPadding(dp(16), dp(12), dp(16), dp(12))
    }
}
