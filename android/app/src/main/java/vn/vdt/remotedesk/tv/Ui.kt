package vn.vdt.remotedesk.tv

import android.content.Context
import android.content.SharedPreferences
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.ColorMatrix
import android.graphics.ColorMatrixColorFilter
import android.graphics.Typeface
import android.graphics.drawable.BitmapDrawable
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import okhttp3.OkHttpClient
import okhttp3.Request
import java.io.File
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.util.concurrent.TimeUnit
import javax.net.ssl.SSLContext
import javax.net.ssl.X509TrustManager
import kotlin.math.roundToInt

// Màu, nét vẽ và hình nền dùng chung cho hai màn. Màu lấy theo bản tối của app PC, kích thước tính bằng dp.
const val DESK = 0xFF1E2226.toInt()
const val INK = 0xFFF1F3F5.toInt()
const val SLATE = 0xFFB4BDC6.toInt()  // sáng hơn app PC một nấc: chữ phụ nằm trên hình nền, nhìn từ xa
const val BTN = 0xFF30363C.toInt()
const val ACTION = 0xFF2974D4.toInt()
const val WARN = 0xFFFFB35C.toInt()
const val LED = 0xFF3AD07E.toInt()
const val LED_OFF = 0xFF6A727A.toInt()
const val BEZEL = 0xFF050607.toInt()
const val DARK = 0xFF0F1317.toInt()

fun Context.dp(v: Int) = (v * resources.displayMetrics.density).roundToInt()
fun View.dp(v: Int) = context.dp(v)

fun Context.box(color: Int, radius: Int = 7, line: Int = 0) = GradientDrawable().apply {
    cornerRadius = dp(radius).toFloat()
    setColor(color)
    if (line != 0) setStroke(dp(3), line)
}

/** Nền của nút và hàng: viền trắng khi được chọn, nhìn từ xa trên TV vẫn biết đang ở đâu. */
fun Context.focusBox(color: Int): Drawable = StateListDrawable().apply {
    addState(intArrayOf(android.R.attr.state_focused), box(if (color == 0) BTN else color, 7, Color.WHITE))
    addState(intArrayOf(android.R.attr.state_pressed), box(BTN))
    addState(intArrayOf(), box(color))
}

fun Context.label(s: String, size: Float, color: Int = INK, bold: Boolean = false) = TextView(this).apply {
    text = s
    textSize = size
    setTextColor(color)
    if (bold) typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
}

fun lp(w: Int, h: Int, weight: Float = 0f, more: LinearLayout.LayoutParams.() -> Unit = {}) = LinearLayout.LayoutParams(w, h, weight).apply(more)

/** Hàng cuộn ngang; bản thân nó không nhận con trỏ, chỉ các ô bên trong. */
fun Context.scroller(row: View) = HorizontalScrollView(this).apply {
    isHorizontalScrollBarEnabled = false
    isFocusable = false
    addView(row)
}

/** Một ô trong hàng: hình ở trên, tên ở dưới. Được chọn thì lớn lên, có viền trắng. w, h: cỡ của hình, dp. */
fun Context.tile(face: View, w: Int, h: Int, name: String, chosen: () -> Unit = {}, click: () -> Unit) = LinearLayout(this).apply {
    val ring = FrameLayout(context).apply {
        setPadding(dp(5), dp(5), dp(5), dp(5))
        addView(face, FrameLayout.LayoutParams(dp(w), dp(h)))
        addOnLayoutChangeListener { v, l, t, r, b, _, _, _, _ ->  // không đặt lúc nhận con trỏ: ô đầu được chọn khi chưa có kích thước
            v.pivotX = (r - l) / 2f
            v.pivotY = (b - t).toFloat()  // lớn lên phía trên, không đè tên
        }
    }
    val under = context.label(name, 15f, SLATE).apply {
        maxLines = 1
        ellipsize = TextUtils.TruncateAt.END
        setPadding(dp(5), 0, 0, 0)
    }
    orientation = LinearLayout.VERTICAL
    clipChildren = false
    addView(ring, lp(-2, -2))
    addView(under, lp(dp(w + 5), -2) { topMargin = dp(6) })
    isFocusable = true
    setOnClickListener { click() }
    setOnFocusChangeListener { _, f ->
        ring.foreground = if (f) context.box(0, 14, Color.WHITE) else null
        val big = if (f) 1 + 16f / w else 1f  // rộng thêm 16 dp dù ô to hay nhỏ: không đè sang ô bên cạnh
        ring.animate().scaleX(big).scaleY(big).setDuration(120).start()
        under.setTextColor(if (f) INK else SLATE)
        if (f) chosen()
    }
}

/** Một PC vẽ thành màn hình: viền máy, hình nền, đèn nguồn ở góc. PC tắt thì hình xám và tối. w: bề ngang, dp. */
class Screen(c: Context, w: Int) : FrameLayout(c) {
    companion object { fun tall(w: Int) = 6 + (w - 12) * 10 / 16 + 13 }  // dp

    private val img = ImageView(c).apply {
        scaleType = ImageView.ScaleType.CENTER_CROP
        background = c.box(DESK, 5)
        clipToOutline = true
    }
    private val led = View(c)

    init {
        background = c.box(BEZEL, 10)
        setPadding(dp(6), dp(6), dp(6), 0)
        addView(img, LayoutParams(-1, dp((w - 12) * 10 / 16)))
        addView(led, LayoutParams(dp(13), dp(3), Gravity.BOTTOM or Gravity.END).apply { bottomMargin = dp(5); rightMargin = dp(8) })
    }

    fun show(wall: Drawable, on: Boolean) {
        img.setImageDrawable(wall)
        img.colorFilter = if (on) null else Walls.DIM
        led.background = context.box(if (on) LED else LED_OFF, 2)
    }
}

/** Phần nền của cả hai màn: hình nền của PC đang chọn phủ kín, tối dần về bên trái và phía dưới, tên và trạng thái đè lên. */
class Stage(c: Context) : FrameLayout(c) {
    private val under = ImageView(c).apply { scaleType = ImageView.ScaleType.CENTER_CROP }  // hình trước đó, để chuyển mờ
    private val front = ImageView(c).apply { scaleType = ImageView.ScaleType.CENTER_CROP }
    private val title = c.label("", 44f, bold = true).apply { maxLines = 1; ellipsize = TextUtils.TruncateAt.END }
    private val state = c.label("", 19f, 0xFFD5DBE1.toInt()).apply { maxWidth = dp(640) }
    private val led = View(c)
    private var shown: Any? = null

    init {
        background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(0xFF2A3038.toInt(), DARK))
        addView(under, LayoutParams(-1, -1))
        addView(front, LayoutParams(-1, -1))
        for ((way, colors) in listOf(
            GradientDrawable.Orientation.LEFT_RIGHT to intArrayOf(0xCC0F1317.toInt(), 0x590F1317, 0x000F1317),
            GradientDrawable.Orientation.BOTTOM_TOP to intArrayOf(0xF00F1317.toInt(), 0x730F1317, 0x000F1317)))
            addView(View(c).apply { background = GradientDrawable(way, colors) }, LayoutParams(-1, -1))
        addView(LinearLayout(c).apply {
            orientation = LinearLayout.VERTICAL
            addView(title)
            addView(LinearLayout(c).apply {
                addView(led, lp(dp(10), dp(10)) { topMargin = dp(9); rightMargin = dp(10) })
                addView(state)
            }, lp(-1, -2) { topMargin = dp(4) })
        }, LayoutParams(-1, -2).apply { topMargin = resources.displayMetrics.heightPixels / 5; leftMargin = dp(52); rightMargin = dp(52) })
    }

    /** on: đèn trạng thái của PC; null: không phải PC nên không có đèn. */
    fun say(name: String, text: String, on: Boolean?) {
        title.text = name
        state.text = text
        led.visibility = if (on == null) GONE else VISIBLE
        led.background = context.box(if (on == true) LED else LED_OFF, 5)
    }

    /** Đổi hình phủ nền, chuyển mờ. key: cùng một hình thì thôi. */
    fun wall(key: Any, make: () -> Drawable, on: Boolean) {
        val now = key to on
        if (now == shown) return
        shown = now
        under.setImageDrawable(front.drawable)
        front.animate().cancel()
        front.setImageDrawable(make())
        front.colorFilter = if (on) null else Walls.DIM
        front.alpha = 0f
        front.animate().alpha(1f).setDuration(220).start()
    }

    fun bare() { shown = null; under.setImageDrawable(null); front.setImageDrawable(null) }  // không còn PC nào
}

/**
 * Hình nền của từng PC, TV giữ một bản để lúc PC tắt vẫn nhận ra máy. PC chỉ đưa cho thiết bị có khoá (GET /art?id=wall);
 * PC chạy bản cũ trả 404 thì dùng màu theo tên.
 */
object Walls {
    val DIM = ColorMatrixColorFilter(ColorMatrix().apply {
        setSaturation(0f)
        postConcat(ColorMatrix().apply { setScale(.34f, .34f, .34f, 1f) })
    })
    private val asked = HashSet<String>()

    private fun file(c: Context, addr: String) = File(c.filesDir, "hinh_nen/" + Proto.sha256(addr.toByteArray()).take(16) + ".jpg")

    fun cached(c: Context, addr: String): Bitmap? = file(c, addr).takeIf { it.exists() }?.let { BitmapFactory.decodeFile(it.path) }

    fun drawable(c: Context, pic: Bitmap?, name: String): Drawable = pic?.let { BitmapDrawable(c.resources, it) } ?: run {
        val h = Proto.hue(name).toFloat()  // cùng cách tính với app PC và iPhone: cùng máy thì cùng màu
        GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
            intArrayOf(Color.HSVToColor(floatArrayOf(h, .45f, .62f)), Color.HSVToColor(floatArrayOf((h + 25) % 360, .55f, .30f))))
    }

    /** Hỏi PC hình nền đang dùng, mỗi lần mở app và sau mỗi lần vào PC thì hỏi một lần. Gọi ở luồng nền; null: không có gì mới. */
    fun fetch(c: Context, prefs: SharedPreferences, addr: String): Bitmap? {
        val tok = prefs.getString("tok:$addr", null) ?: return null
        if (prefs.getString("pin:$addr", null) == null) return null  // chưa ghim chứng chỉ thì không đưa khoá
        if (!synchronized(asked) { asked.add(addr) }) return null  // hỏi lại bằng khoá đã hết hạn là PC tính sai mật khẩu
        return runCatching {
            val call = Net.client(prefs, addr).newCall(Request.Builder().url("https://$addr/art?id=wall").header("X-Token", tok).build())
            call.timeout().timeout(10, TimeUnit.SECONDS)
            val b = call.execute().use { r ->
                if (r.code == 401) prefs.edit().remove("tok:$addr").apply()  // PC đã thu hồi khoá: lần tới hỏi tài khoản
                if (r.isSuccessful) r.body!!.bytes() else null
            } ?: return null
            BitmapFactory.decodeByteArray(b, 0, b.size)?.also { file(c, addr).apply { parentFile!!.mkdirs() }.writeBytes(b) }
        }.onFailure { again(addr) }.getOrNull()  // rớt mạng: lần sau hỏi lại
    }

    fun again(addr: String) { synchronized(asked) { asked.remove(addr) } }

    fun forget(c: Context, addr: String) { file(c, addr).delete(); again(addr) }
}

/** HTTPS và WebSocket tới PC. Chứng chỉ tự ký của PC: tin lần đầu và ghi nhớ SHA-256, lần sau khác thì từ chối (chống giả PC). */
object Net {
    private val clients = HashMap<String, OkHttpClient>()

    @Synchronized fun client(prefs: SharedPreferences, addr: String): OkHttpClient = clients.getOrPut(addr) {
        val tm = object : X509TrustManager {
            override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {
                val h = Proto.sha256(chain[0].encoded)
                val pinned = prefs.getString("pin:$addr", null)
                if (pinned == null) prefs.edit().putString("pin:$addr", h).apply()
                else if (pinned != h) throw CertificateException("pin")
            }
            override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) = throw CertificateException()
            override fun getAcceptedIssuers() = arrayOf<X509Certificate>()
        }
        val ssl = SSLContext.getInstance("TLS").apply { init(null, arrayOf(tm), null) }
        OkHttpClient.Builder().sslSocketFactory(ssl.socketFactory, tm).hostnameVerifier { _, _ -> true }
            .connectTimeout(8, TimeUnit.SECONDS).readTimeout(0, TimeUnit.SECONDS).build()
    }
}
