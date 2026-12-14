package vn.vdt.remotedesk.tv

import android.app.Activity
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInstaller
import android.os.Build
import okhttp3.OkHttpClient
import okhttp3.Request
import org.json.JSONObject
import java.util.concurrent.TimeUnit

/**
 * Cập nhật trong app: hỏi bản mới nhất ở GitHub Releases, tải APK của TV và cài bằng PackageInstaller (Android hỏi xác
 * nhận một lần). Chỉ cài đè được khi APK mới ký cùng khoá với bản đang cài (từ v1.6.0 các bản phát hành ký khoá cố định).
 */
object Updater {
    private const val LATEST = "https://api.github.com/repos/ductruongvu23/remote-desk/releases/latest"
    const val ACTION_DONE = "vn.vdt.remotedesk.tv.INSTALLED"

    data class Release(val tag: String, val apk: String, val size: Long)

    private val http by lazy { OkHttpClient.Builder().connectTimeout(10, TimeUnit.SECONDS).readTimeout(30, TimeUnit.SECONDS).build() }

    fun current(c: Context): String = c.packageManager.getPackageInfo(c.packageName, 0).versionName ?: "dev"

    /** Chạy ở luồng nền. Trả bản mới hơn bản đang cài, hoặc null. Lỗi mạng thì ném IOException. */
    fun check(c: Context): Release? {
        val req = Request.Builder().url(LATEST).header("Accept", "application/vnd.github+json")
            .header("User-Agent", "RemoteDesk-TV").build()
        val j = http.newCall(req).execute().use { r ->
            if (!r.isSuccessful) throw java.io.IOException("GitHub trả ${r.code}")
            JSONObject(r.body!!.string())
        }
        val tag = j.optString("tag_name")
        if (!Proto.newer(tag, current(c))) return null
        val assets = j.optJSONArray("assets") ?: return null
        for (i in 0 until assets.length()) {
            val a = assets.getJSONObject(i)
            val name = a.optString("name")
            if (name.contains("AndroidTV") && name.endsWith(".apk"))
                return Release(tag, a.getString("browser_download_url"), a.optLong("size"))
        }
        return null
    }

    /** Chạy ở luồng nền: tải thẳng vào phiên cài đặt rồi gửi cho hệ thống. Kết quả về MainActivity (ACTION_DONE). */
    fun install(a: Activity, r: Release, progress: (Int) -> Unit) {
        val pi = a.packageManager.packageInstaller
        val params = PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL)
        if (Build.VERSION.SDK_INT >= 31) params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED)
        val id = pi.createSession(params)
        try {
            pi.openSession(id).use { s ->
                http.newCall(Request.Builder().url(r.apk).header("User-Agent", "RemoteDesk-TV").build()).execute().use { resp ->
                    if (!resp.isSuccessful) throw java.io.IOException("tải APK lỗi ${resp.code}")
                    val body = resp.body!!
                    val total = body.contentLength().takeIf { it > 0 } ?: r.size
                    s.openWrite("app.apk", 0, total.takeIf { it > 0 } ?: -1).use { out ->
                        val buf = ByteArray(64 shl 10)
                        var done = 0L
                        var last = -1
                        body.byteStream().use { inp ->
                            while (true) {
                                val n = inp.read(buf)
                                if (n < 0) break
                                out.write(buf, 0, n)
                                done += n
                                val pct = if (total > 0) (done * 100 / total).toInt() else -1
                                if (pct != last) { last = pct; progress(pct) }
                            }
                        }
                        s.fsync(out)
                    }
                }
                val flags = PendingIntent.FLAG_UPDATE_CURRENT or (if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0)
                val done = PendingIntent.getActivity(a, 1, Intent(a, MainActivity::class.java).setAction(ACTION_DONE), flags)
                s.commit(done.intentSender)
            }
        } catch (e: Exception) {
            runCatching { pi.abandonSession(id) }
            throw e
        }
    }
}
