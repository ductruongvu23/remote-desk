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

    /** "192.168.1.6" -> "192.168.1.6:8443" */
    fun normalize(a: String): String = a.trim().let { if (it.isEmpty() || ':' in it) it else "$it:8443" }

    fun sha256(b: ByteArray): String = MessageDigest.getInstance("SHA-256").digest(b).joinToString("") { "%02x".format(it) }
}
