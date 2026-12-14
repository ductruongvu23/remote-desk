package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.hardware.input.InputManager
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Bundle
import android.text.InputType
import android.text.SpannableString
import android.text.Spanned
import android.text.style.ForegroundColorSpan
import android.text.style.RelativeSizeSpan
import android.view.InputDevice
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.net.InetSocketAddress
import java.net.Socket

/**
 * Màn đầu cho TV (đi bằng remote, bàn phím hoặc tay cầm): PC đang có trong mạng (mDNS _remotedesk._tcp), PC đã lưu kèm
 * trạng thái trực tuyến (giữ lâu để quên), ô nhập địa chỉ và tài khoản. Lần đầu đăng nhập bằng tài khoản của PC; PC cấp
 * khoá thiết bị nên lần sau vào thẳng. Có tay cầm thì chọn sẵn PC đầu tiên đang trực tuyến, bấm A là vào.
 */
class MainActivity : Activity() {
    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private val nsd by lazy { getSystemService(Context.NSD_SERVICE) as NsdManager }
    private lateinit var found: LinearLayout
    private lateinit var saved: LinearLayout
    private lateinit var addr: EditText
    private lateinit var user: EditText
    private lateinit var pass: EditText
    private lateinit var padHint: TextView
    private var discovery: NsdManager.DiscoveryListener? = null
    private val input by lazy { getSystemService(Context.INPUT_SERVICE) as InputManager }
    private val padListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) = showPad()
        override fun onInputDeviceRemoved(id: Int) = showPad()
        override fun onInputDeviceChanged(id: Int) {}
    }

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        val pad = 56
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(pad * 2, pad, pad * 2, pad) }
        col.addView(text("Remote Desk", 40f, 0xFFFFFFFF))
        col.addView(text("Điều khiển PC Windows bằng chuột, bàn phím hoặc tay cầm cắm vào TV. Trên PC mở Remote Desk.", 20f, 0xFFA1A1A6))
        padHint = text("", 20f, 0xFF30D158)
        col.addView(padHint)
        col.addView(text("PC trong mạng", 24f, 0xFFFFFFFF, top = 40))
        found = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(found)
        col.addView(text("PC đã lưu (giữ lâu để quên)", 24f, 0xFFFFFFFF, top = 32))
        saved = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(saved)
        col.addView(text("Kết nối bằng địa chỉ", 24f, 0xFFFFFFFF, top = 32))
        addr = field("IP hoặc tên miền của PC, ví dụ 192.168.1.6", InputType.TYPE_TEXT_VARIATION_URI)
        user = field("Tên đăng nhập (tài khoản tạo trên PC)", InputType.TYPE_TEXT_VARIATION_NORMAL)
        pass = field("Mật khẩu (lần sau không cần)", InputType.TYPE_TEXT_VARIATION_PASSWORD)
        listOf(addr, user, pass).forEach(col::addView)
        col.addView(button("Kết nối") { open(addr.text.toString()) })
        col.addView(CheckBox(this).apply {
            text = "TV làm màn hình thứ 2 của PC (cần driver màn hình ảo trên PC)"
            textSize = 20f
            setTextColor(0xFFFFFFFF.toInt())
            isChecked = prefs.getBoolean("disp2", false)
            setOnCheckedChangeListener { _, on -> prefs.edit().putBoolean("disp2", on).apply() }
        })
        col.addView(text("Trong lúc điều khiển: chuột và bàn phím của TV điều khiển PC. Bấm nút Quay lại trên remote 2 lần để thoát.",
            18f, 0xFFA1A1A6, top = 24))
        setContentView(ScrollView(this).apply { setBackgroundColor(0xFF18181B.toInt()); addView(col) })
    }

    override fun onResume() {
        super.onResume()
        input.registerInputDeviceListener(padListener, null)
        showPad()
        showSaved()
        found.removeAllViews()
        found.addView(text("Đang tìm…", 20f, 0xFFA1A1A6))
        discovery = object : NsdManager.DiscoveryListener {
            override fun onServiceFound(s: NsdServiceInfo) { runOnUiThread { addFound(s) } }
            override fun onServiceLost(s: NsdServiceInfo) {}
            override fun onDiscoveryStarted(t: String) {}
            override fun onDiscoveryStopped(t: String) {}
            override fun onStartDiscoveryFailed(t: String, e: Int) {}
            override fun onStopDiscoveryFailed(t: String, e: Int) {}
        }
        nsd.discoverServices("_remotedesk._tcp", NsdManager.PROTOCOL_DNS_SD, discovery)
    }

    override fun onPause() {
        input.unregisterInputDeviceListener(padListener)
        discovery?.let { runCatching { nsd.stopServiceDiscovery(it) } }
        discovery = null
        super.onPause()
    }

    private fun addFound(s: NsdServiceInfo) {
        if (found.getChildAt(0) is TextView && found.getChildAt(0) !is Button) found.removeAllViews()
        found.addView(button("") {
            @Suppress("DEPRECATION")
            nsd.resolveService(s, object : NsdManager.ResolveListener {
                override fun onServiceResolved(r: NsdServiceInfo) {
                    runOnUiThread { open("${r.host.hostAddress}:${r.port}") }
                }
                override fun onResolveFailed(r: NsdServiceInfo, e: Int) {
                    runOnUiThread { toast("Không tìm được địa chỉ PC này. Nhập IP ở dưới.") }
                }
            })
        }.apply { text = status(s.serviceName, true) })
    }

    private fun pads() = InputDevice.getDeviceIds().toList().mapNotNull { InputDevice.getDevice(it) }
        .filter { it.supportsSource(InputDevice.SOURCE_GAMEPAD) || it.supportsSource(InputDevice.SOURCE_JOYSTICK) }

    private fun showPad() {
        val p = pads()
        padHint.text = if (p.isEmpty()) "" else "Đã nhận tay cầm ${p[0].name}: cần hoặc D-pad để chọn PC, A để kết nối, B để quay lại. " +
            "Vào PC rồi thì tay cầm thành tay cầm Xbox trên PC."
    }

    /** "● Trực tuyến" xanh hoặc "○ Ngoại tuyến" xám dưới tên máy. */
    private fun status(name: String, state: Boolean?): CharSequence {
        val (t, c) = when (state) {
            true -> "● Trực tuyến" to 0xFF30D158.toInt()
            false -> "○ Ngoại tuyến" to 0xFF8E8E93.toInt()
            null -> "○ Đang kiểm tra…" to 0xFF8E8E93.toInt()
        }
        return SpannableString("$name\n$t").apply {
            setSpan(ForegroundColorSpan(c), name.length + 1, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            setSpan(RelativeSizeSpan(0.75f), name.length + 1, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        }
    }

    private var probeRound = 0

    private fun showSaved() {
        saved.removeAllViews()
        val round = ++probeRound
        var focusedPad = false
        val hosts = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() }
        if (hosts.isEmpty()) saved.addView(text("Chưa có", 20f, 0xFFA1A1A6))
        for (h in hosts) saved.addView(button(h) { open(h) }.apply {
            text = status(h, null)
            val b = this
            Thread {  // mở thử cổng của PC: thông là app trên PC đang chạy
                val up = Proto.hostPort(h)?.let { (host, port) ->
                    runCatching { Socket().use { it.connect(InetSocketAddress(host, port), 2000) } }.isSuccess
                } ?: false
                runOnUiThread {
                    if (round != probeRound) return@runOnUiThread
                    b.text = status(h, up)
                    if (up && !focusedPad && pads().isNotEmpty()) { focusedPad = true; b.requestFocus() }
                }
            }.start()
            setOnLongClickListener {
                prefs.edit().putString("hosts", hosts.filter { it != h }.joinToString("\n"))
                    .remove("tok:$h").remove("pin:$h").apply()
                toast("Đã quên $h")
                showSaved()
                true
            }
        })
    }

    /** Có khoá thiết bị thì vào thẳng; chưa có thì cần tài khoản của PC. */
    private fun open(raw: String) {
        val a = Proto.normalize(raw)
        if (a.isEmpty()) return toast("Nhập địa chỉ PC")
        if (prefs.getString("tok:$a", null) == null && pass.text.isEmpty()) {
            addr.setText(a)
            user.requestFocus()
            return toast("Lần đầu kết nối: nhập tài khoản tạo trên cửa sổ Remote Desk ở PC rồi bấm Kết nối")
        }
        startActivity(Intent(this, StreamActivity::class.java).putExtra("addr", a)
            .putExtra("user", user.text.toString().trim()).putExtra("pass", pass.text.toString()))
        pass.setText("")
    }

    private fun toast(m: String) = Toast.makeText(this, m, Toast.LENGTH_LONG).show()

    private fun text(s: String, size: Float, color: Long, top: Int = 8) = TextView(this).apply {
        text = s
        textSize = size
        setTextColor(color.toInt())
        setPadding(0, top, 0, 8)
    }

    private fun field(hint: String, variation: Int) = EditText(this).apply {
        this.hint = hint
        textSize = 22f
        setSingleLine()
        inputType = InputType.TYPE_CLASS_TEXT or variation
        setTextColor(0xFFFFFFFF.toInt())
        setHintTextColor(0xFF8E8E93.toInt())
    }

    private fun button(label: String, onClick: () -> Unit) = Button(this).apply {
        text = label
        textSize = 22f
        isAllCaps = false
        setOnClickListener { onClick() }
    }
}
