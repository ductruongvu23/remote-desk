package vn.vdt.remotedesk.tv

import android.view.KeyEvent
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/** Self-test của app TV (gradle testDebugUnitTest): tên phím khớp bảng của PC, tách tham số khung khoá, địa chỉ. */
class ProtoTest {
    @Test fun keys() {
        assertEquals("W", Proto.keyName(KeyEvent.KEYCODE_W))
        assertEquals("7", Proto.keyName(KeyEvent.KEYCODE_7))
        assertEquals("F5", Proto.keyName(KeyEvent.KEYCODE_F5))
        assertEquals("BACK", Proto.keyName(KeyEvent.KEYCODE_DEL))
        assertEquals("ESC", Proto.keyName(KeyEvent.KEYCODE_ESCAPE))
        assertEquals("LCTRL", Proto.keyName(KeyEvent.KEYCODE_CTRL_LEFT))
        assertEquals("ENTER", Proto.keyName(KeyEvent.KEYCODE_DPAD_CENTER))
        assertEquals("\\", Proto.keyName(KeyEvent.KEYCODE_BACKSLASH))
        assertNull(Proto.keyName(KeyEvent.KEYCODE_BACK))  // nút Quay lại của remote để thoát, không gửi sang PC
    }

    @Test fun splitH264() {
        val sps = byteArrayOf(0, 0, 0, 1, 0x67, 1, 2)
        val pps = byteArrayOf(0, 0, 0, 1, 0x68, 3)
        val idr = byteArrayOf(0, 0, 0, 1, 0x65, 9, 9)
        val (cfg, frame) = Proto.splitConfig(sps + pps + idr, false)!!
        assertArrayEquals(sps + pps, cfg)
        assertArrayEquals(idr, frame)
        assertNull(Proto.splitConfig(idr, false))  // không có tham số ở đầu
    }

    @Test fun splitHevc() {
        val vps = byteArrayOf(0, 0, 0, 1, 0x40, 1, 0x0c)
        val sps = byteArrayOf(0, 0, 1, 0x42, 1, 1)
        val pps = byteArrayOf(0, 0, 0, 1, 0x44, 1, 0xc0.toByte())
        val idr = byteArrayOf(0, 0, 0, 1, 0x26, 1, 0xaf.toByte())
        val (cfg, frame) = Proto.splitConfig(vps + sps + pps + idr, true)!!
        assertArrayEquals(vps + sps + pps, cfg)
        assertArrayEquals(idr, frame)
    }

    @Test fun gamepad() {  // bit XInput khớp XUSB_BUTTON của ViGEm (PC: pad_report)
        assertEquals(0x1000, Proto.padButton(KeyEvent.KEYCODE_BUTTON_A))
        assertEquals(0x0020, Proto.padButton(KeyEvent.KEYCODE_BUTTON_SELECT))
        assertEquals(0x0008, Proto.padButton(KeyEvent.KEYCODE_DPAD_RIGHT))
        assertEquals(0, Proto.padButton(KeyEvent.KEYCODE_W))
        assertEquals(32767, Proto.stick(2f))
        assertEquals(-32767, Proto.stick(-1f))
        assertEquals(255, Proto.trigger(1f))
        assertEquals(0, Proto.trigger(-0.2f))
        assertEquals(1 or 8, Proto.hat(1f, -1f))
        assertEquals(0, Proto.hat(0.1f, 0f))
        assertEquals("192.168.1.6" to 8443, Proto.hostPort("192.168.1.6:8443"))
        assertNull(Proto.hostPort("abc"))
        assertEquals("LMB", Proto.padMouseKey(KeyEvent.KEYCODE_BUTTON_A))
        assertEquals("RMB", Proto.padMouseKey(KeyEvent.KEYCODE_BUTTON_B))
        assertNull(Proto.padMouseKey(KeyEvent.KEYCODE_W))
    }

    @Test fun address() {
        assertEquals("192.168.1.6:8443", Proto.normalize(" 192.168.1.6 "))
        assertEquals("nha.duckdns.org:9000", Proto.normalize("nha.duckdns.org:9000"))
        assertEquals("", Proto.normalize("  "))
        assertEquals("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", Proto.sha256("abc".toByteArray()))
    }

    @Test fun hue() {  // cùng số trong self-test của app PC và iPhone
        assertEquals(223, Proto.hue("PC-THU"))
        assertEquals(138, Proto.hue("PC văn phòng"))
        assertEquals(248, Proto.hue("MAY-CHOI-GAME"))
        assertEquals(0, Proto.hue(""))
    }

    @Test fun versions() {
        assertEquals(10600, Proto.versionCode("v1.6.0"))
        assertEquals(10501, Proto.versionCode("1.5.1"))
        assertEquals(10200, Proto.versionCode("v1.2.0-beta.1"))
        assertEquals(0, Proto.versionCode("dev"))
        assertEquals(true, Proto.newer("v1.6.0", "1.5.1"))
        assertEquals(false, Proto.newer("v1.5.1", "1.5.1"))
        assertEquals(false, Proto.newer("v1.6.0", "1.0".replace("1.0", "dev")))
        assertEquals(true, Proto.newer("v1.10.0", "1.9.9"))
    }
}
