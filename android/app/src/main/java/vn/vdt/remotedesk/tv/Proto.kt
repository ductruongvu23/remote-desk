package vn.vdt.remotedesk.tv

import android.view.KeyEvent
import java.security.MessageDigest

/** Phần không đụng Android (kiểm bằng ProtoTest): tên phím, tách tham số khung khoá, địa chỉ, băm chứng chỉ. */
object Proto {
    /** Tên phím theo bảng VK của PC (remote_host.cpp, hàm combo); null nếu PC không có phím tương ứng. */
    fun keyName(code: Int): String? = when (code) {
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> ('A' + (code - KeyEvent.KEYCODE_A)).toString()
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> ('0' + (code - KeyEvent.KEYCODE_0)).toString()
        in KeyEvent.KEYCODE_NUMPAD_0..KeyEvent.KEYCODE_NUMPAD_9 -> ('0' + (code - KeyEvent.KEYCODE_NUMPAD_0)).toString()
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> "F" + (code - KeyEvent.KEYCODE_F1 + 1)
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER, KeyEvent.KEYCODE_DPAD_CENTER -> "ENTER"
        KeyEvent.KEYCODE_ESCAPE -> "ESC"
        KeyEvent.KEYCODE_TAB -> "TAB"
        KeyEvent.KEYCODE_SPACE -> "SPACE"
        KeyEvent.KEYCODE_DEL -> "BACK"  // Android gọi Backspace là DEL
        KeyEvent.KEYCODE_FORWARD_DEL -> "DEL"
        KeyEvent.KEYCODE_INSERT -> "INS"
        KeyEvent.KEYCODE_MOVE_HOME -> "HOME"
        KeyEvent.KEYCODE_MOVE_END -> "END"
        KeyEvent.KEYCODE_PAGE_UP -> "PGUP"
        KeyEvent.KEYCODE_PAGE_DOWN -> "PGDN"
        KeyEvent.KEYCODE_DPAD_UP -> "UP"
        KeyEvent.KEYCODE_DPAD_DOWN -> "DOWN"
        KeyEvent.KEYCODE_DPAD_LEFT -> "LEFT"
        KeyEvent.KEYCODE_DPAD_RIGHT -> "RIGHT"
        KeyEvent.KEYCODE_SHIFT_LEFT -> "LSHIFT"
        KeyEvent.KEYCODE_SHIFT_RIGHT -> "RSHIFT"
        KeyEvent.KEYCODE_CTRL_LEFT -> "LCTRL"
        KeyEvent.KEYCODE_CTRL_RIGHT -> "RCTRL"
        KeyEvent.KEYCODE_ALT_LEFT -> "LALT"
        KeyEvent.KEYCODE_ALT_RIGHT -> "RALT"
        KeyEvent.KEYCODE_META_LEFT, KeyEvent.KEYCODE_META_RIGHT -> "WIN"
        KeyEvent.KEYCODE_CAPS_LOCK -> "CAPS"
        KeyEvent.KEYCODE_BREAK -> "PAUSE"
        KeyEvent.KEYCODE_SYSRQ -> "PRTSC"
        KeyEvent.KEYCODE_MENU -> "MENU"
        KeyEvent.KEYCODE_SEMICOLON -> ";"
        KeyEvent.KEYCODE_EQUALS -> "="
        KeyEvent.KEYCODE_COMMA -> ","
        KeyEvent.KEYCODE_MINUS -> "-"
        KeyEvent.KEYCODE_PERIOD -> "."
        KeyEvent.KEYCODE_SLASH -> "/"
        KeyEvent.KEYCODE_GRAVE -> "`"
        KeyEvent.KEYCODE_LEFT_BRACKET -> "["
        KeyEvent.KEYCODE_BACKSLASH -> "\\"
        KeyEvent.KEYCODE_RIGHT_BRACKET -> "]"
        KeyEvent.KEYCODE_APOSTROPHE -> "'"
        else -> null
    }

    /** Khung khoá Annex B: tách phần tham số đầu khung (SPS/PPS, thêm VPS với HEVC) để báo MediaCodec trước. */
    fun splitConfig(d: ByteArray, hevc: Boolean): Pair<ByteArray, ByteArray>? {
        var j = 0
        while (j + 3 <= d.size) {
            if (d[j].toInt() == 0 && d[j + 1].toInt() == 0 && d[j + 2].toInt() == 1 && j + 3 < d.size) {
                val h = d[j + 3].toInt()
                val param = if (hevc) (h shr 1 and 63) in 32..34 else (h and 31) == 7 || (h and 31) == 8
                if (!param) {
                    val end = if (j > 0 && d[j - 1].toInt() == 0) j - 1 else j  // mã đầu 4 byte 00 00 00 01
                    return if (end > 0) d.copyOfRange(0, end) to d.copyOfRange(end, d.size) else null
                }
                j += 3
            } else j++
        }
        return null
    }

    /** Nút tay cầm -> bit nút XInput của tay cầm Xbox ảo trên PC (ViGEmBus); 0 nếu không phải nút tay cầm. */
    fun padButton(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_DPAD_CENTER -> 0x1000  // vài tay cầm báo nút A là DPAD_CENTER
        KeyEvent.KEYCODE_BUTTON_B -> 0x2000
        KeyEvent.KEYCODE_BUTTON_X -> 0x4000
        KeyEvent.KEYCODE_BUTTON_Y -> 0x8000
        KeyEvent.KEYCODE_BUTTON_L1 -> 0x0100
        KeyEvent.KEYCODE_BUTTON_R1 -> 0x0200
        KeyEvent.KEYCODE_BUTTON_THUMBL -> 0x0040
        KeyEvent.KEYCODE_BUTTON_THUMBR -> 0x0080
        KeyEvent.KEYCODE_BUTTON_START -> 0x0010
        KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BACK -> 0x0020  // nút View/Back của tay cầm
        KeyEvent.KEYCODE_BUTTON_MODE -> 0x0400
        KeyEvent.KEYCODE_DPAD_UP -> 0x0001
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x0002
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x0004
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x0008
        else -> 0
    }

    /** Tay cầm ở chế độ chuột: nút -> phím/chuột của PC. */
    fun padMouseKey(code: Int): String? = when (code) {
        KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_DPAD_CENTER -> "LMB"
        KeyEvent.KEYCODE_BUTTON_B -> "RMB"
        KeyEvent.KEYCODE_BUTTON_X -> "ENTER"
        KeyEvent.KEYCODE_BUTTON_Y -> "ESC"
        KeyEvent.KEYCODE_BUTTON_THUMBL -> "MMB"
        KeyEvent.KEYCODE_BUTTON_L1 -> "PGUP"
        KeyEvent.KEYCODE_BUTTON_R1 -> "PGDN"
        KeyEvent.KEYCODE_BUTTON_START -> "WIN"
        KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BACK -> "TAB"
        KeyEvent.KEYCODE_DPAD_UP -> "UP"
        KeyEvent.KEYCODE_DPAD_DOWN -> "DOWN"
        KeyEvent.KEYCODE_DPAD_LEFT -> "LEFT"
        KeyEvent.KEYCODE_DPAD_RIGHT -> "RIGHT"
        else -> null
    }

    /** Cần analog -1..1 -> -32768..32767 (trục dọc phải đảo trước khi gọi: Android lên là âm, XInput lên là dương). */
    fun stick(v: Float): Int = (v.coerceIn(-1f, 1f) * 32767).toInt()
    fun trigger(v: Float): Int = (v.coerceIn(0f, 1f) * 255).toInt()
    /** Phím mũi tên dạng trục (HAT) -> bit D-pad. */
    fun hat(x: Float, y: Float): Int =
        (if (y < -0.5f) 1 else 0) or (if (y > 0.5f) 2 else 0) or (if (x < -0.5f) 4 else 0) or (if (x > 0.5f) 8 else 0)

    /** "192.168.1.6:8443" -> ("192.168.1.6", 8443) */
    fun hostPort(a: String): Pair<String, Int>? {
        val i = a.lastIndexOf(':')
        val p = a.substring(i + 1).toIntOrNull() ?: return null
        return if (i > 0) a.substring(0, i) to p else null
    }

    /** "192.168.1.6" -> "192.168.1.6:8443" */
    fun normalize(a: String): String = a.trim().let { if (it.isEmpty() || ':' in it) it else "$it:8443" }

    /** "v1.6.0" / "1.6.0-beta.1" -> 10600 (versionCode của APK; so bản trên GitHub với bản đang cài). 0 nếu không đọc được. */
    fun versionCode(v: String): Int {
        val p = v.trim().removePrefix("v").substringBefore('-').split('.').map { it.toIntOrNull() ?: return 0 }
        if (p.isEmpty() || p.size > 3 || p.any { it !in 0..99 }) return 0
        return p.getOrElse(0) { 0 } * 10000 + p.getOrElse(1) { 0 } * 100 + p.getOrElse(2) { 0 }
    }

    /** Bản trên GitHub có mới hơn bản đang cài không (bản dev/không đọc được thì không báo). */
    fun newer(remote: String, local: String): Boolean = versionCode(local).let { l -> l > 0 && versionCode(remote) > l }

    /** Sắc độ 0..359 của PC chưa có hình nền, tính theo tên: cùng số với app PC (name_hue) và iPhone. */
    fun hue(name: String): Int = (name.toByteArray().fold(0) { h, b -> h * 31 + (b.toInt() and 255) }.toUInt() % 360u).toInt()

    fun sha256(b: ByteArray): String = MessageDigest.getInstance("SHA-256").digest(b).joinToString("") { "%02x".format(it) }
}
