package vn.vdt.remotedesk.tv

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Bundle
import android.text.InputType
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast

/**
 * Màn đầu cho TV (đi bằng remote hoặc bàn phím): PC đang có trong mạng (mDNS _remotedesk._tcp), PC đã lưu (giữ lâu để
 * quên), ô nhập địa chỉ và tài khoản. Lần đầu đăng nhập bằng tài khoản của PC; PC cấp khoá thiết bị nên lần sau vào thẳng.
 */
class MainActivity : Activity() {
    private val prefs by lazy { getSharedPreferences("rd", Context.MODE_PRIVATE) }
    private val nsd by lazy { getSystemService(Context.NSD_SERVICE) as NsdManager }
    private lateinit var found: LinearLayout
    private lateinit var saved: LinearLayout
    private lateinit var addr: EditText
    private lateinit var user: EditText
    private lateinit var pass: EditText
    private var discovery: NsdManager.DiscoveryListener? = null

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        val pad = 56
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(pad * 2, pad, pad * 2, pad) }
        col.addView(text("Remote Desk", 40f, 0xFFFFFFFF))
        col.addView(text("Điều khiển PC Windows bằng chuột và bàn phím cắm vào TV. Trên PC mở Remote Desk, cùng mạng với TV.", 20f, 0xFFA1A1A6))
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
        col.addView(text("Trong lúc điều khiển: chuột và bàn phím của TV điều khiển PC. Bấm nút Quay lại trên remote 2 lần để thoát.",
            18f, 0xFFA1A1A6, top = 24))
        setContentView(ScrollView(this).apply { setBackgroundColor(0xFF18181B.toInt()); addView(col) })
    }

    override fun onResume() {
        super.onResume()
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
        discovery?.let { runCatching { nsd.stopServiceDiscovery(it) } }
        discovery = null
        super.onPause()
    }

    private fun addFound(s: NsdServiceInfo) {
        if (found.getChildAt(0) is TextView && found.getChildAt(0) !is Button) found.removeAllViews()
        found.addView(button(s.serviceName) {
            @Suppress("DEPRECATION")
            nsd.resolveService(s, object : NsdManager.ResolveListener {
                override fun onServiceResolved(r: NsdServiceInfo) {
                    runOnUiThread { open("${r.host.hostAddress}:${r.port}") }
                }
                override fun onResolveFailed(r: NsdServiceInfo, e: Int) {
                    runOnUiThread { toast("Không tìm được địa chỉ PC này. Nhập IP ở dưới.") }
                }
            })
        })
    }

    private fun showSaved() {
        saved.removeAllViews()
        val hosts = prefs.getString("hosts", "")!!.split("\n").filter { it.isNotEmpty() }
        if (hosts.isEmpty()) saved.addView(text("Chưa có", 20f, 0xFFA1A1A6))
        for (h in hosts) saved.addView(button(h) { open(h) }.apply {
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
