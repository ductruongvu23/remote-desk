package vn.vdt.remotedesk.tv

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.view.InputDevice

/**
 * Bật tay cầm (Bluetooth nối lại) hoặc cắm tay cầm USB vào TV thì mở Remote Desk, như máy chơi game.
 * Android 10+ chỉ cho mở app từ nền khi app có quyền "Hiển thị trên ứng dụng khác" (bật trong màn Cài đặt của app).
 */
class PadReceiver : BroadcastReceiver() {
    override fun onReceive(c: Context, i: Intent) {
        val prefs = c.getSharedPreferences("rd", Context.MODE_PRIVATE)
        if (!prefs.getBoolean("autoOpen", true) || StreamActivity.active || MainActivity.visible) return
        @Suppress("DEPRECATION")
        val usb: UsbDevice? = if (i.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) i.getParcelableExtra(UsbManager.EXTRA_DEVICE) else null
        val before = pads().map { it.id }.toSet()  // tay cầm đã có sẵn: nối loa/tai nghe Bluetooth không được mở app
        val done = goAsync()
        Thread {  // tay cầm hiện thành thiết bị nhập sau khi nối vài trăm ms
            try {
                for (k in 0 until 12) {
                    Thread.sleep(400)
                    if (pads().any { it.id !in before && (usb == null || (it.vendorId == usb.vendorId && it.productId == usb.productId)) }) {
                        c.startActivity(Intent(c, MainActivity::class.java).putExtra("pad", true)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP))
                        break
                    }
                }
            } catch (_: Exception) {
            } finally {
                done.finish()
            }
        }.start()
    }

    companion object {
        /** Tay cầm thật (có cần analog), không tính remote của TV. */
        fun pads(): List<InputDevice> = InputDevice.getDeviceIds().toList().mapNotNull { InputDevice.getDevice(it) }
            .filter { it.supportsSource(InputDevice.SOURCE_JOYSTICK) && (Build.VERSION.SDK_INT < 29 || it.isExternal) }
    }
}
