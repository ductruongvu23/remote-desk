package vn.vdt.remotedesk.tv

import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.view.Surface

/**
 * Giải mã phần cứng (MediaCodec) lên Surface. Gói từ PC: byte cờ (bit 0 khung khoá, bit 1 HEVC) + Annex B.
 * Bộ giải mã mở ở khung khoá đầu tiên; lỗi thì đóng lại và xin khung khoá (needKey).
 */
class Decoder(private val surface: Surface, private val needKey: () -> Unit) {
    @Volatile var rotation = 0  // xoay hình theo chiều kim đồng hồ: 0, 90, 180, 270 (TV treo dọc); đổi xong gọi release() để mở lại
    private var codec: MediaCodec? = null
    private var hevc = false
    private var pts = 0L
    @Volatile private var running = false

    companion object {
        /** TV có giải mã HEVC bằng phần cứng không: báo PC để chọn HEVC (nét hơn ở cùng bitrate) hay H.264. */
        val hevcSupported: Boolean by lazy {
            MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.any { c ->
                !c.isEncoder && c.supportedTypes.any { it.equals(MediaFormat.MIMETYPE_VIDEO_HEVC, true) } &&
                    (Build.VERSION.SDK_INT < 29 || c.isHardwareAccelerated)
            }
        }
    }

    @Synchronized
    fun feed(msg: ByteArray) {
        if (msg.size < 2) return
        val key = msg[0].toInt() and 1 != 0
        val h = msg[0].toInt() and 2 != 0
        val data = msg.copyOfRange(1, msg.size)
        try {
            if (codec == null || h != hevc) {
                release()
                if (!key) return needKey()
                start(h)
                Proto.splitConfig(data, h)?.let { (cfg, frame) ->
                    queue(cfg, MediaCodec.BUFFER_FLAG_CODEC_CONFIG)
                    queue(frame, MediaCodec.BUFFER_FLAG_KEY_FRAME)
                    return
                }
            }
            queue(data, if (key) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
        } catch (e: Exception) {  // bộ giải mã hỏng (đổi độ phân giải lạ, thiếu bộ nhớ...): mở lại từ khung khoá kế
            release()
            needKey()
        }
    }

    private fun start(h: Boolean) {
        hevc = h
        val mime = if (h) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
        val f = MediaFormat.createVideoFormat(mime, 3840, 2160)  // kích thước tối đa; thật lấy từ SPS
        f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 shl 20)  // khung khoá 4K có thể vài trăm KB
        f.setInteger(MediaFormat.KEY_PRIORITY, 0)  // thời gian thực
        f.setInteger(MediaFormat.KEY_ROTATION, rotation)
        if (Build.VERSION.SDK_INT >= 30) f.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        val c = MediaCodec.createDecoderByType(mime)
        c.configure(f, surface, null, 0)
        c.start()
        codec = c
        running = true
        Thread {  // lấy khung đã giải và hiện ngay
            val info = MediaCodec.BufferInfo()
            while (running) {
                try {
                    val i = c.dequeueOutputBuffer(info, 10_000)
                    if (i >= 0) c.releaseOutputBuffer(i, true)
                } catch (e: IllegalStateException) {
                    break
                }
            }
        }.start()
    }

    private fun queue(b: ByteArray, flags: Int) {
        val c = codec ?: return
        val i = c.dequeueInputBuffer(200_000)
        if (i < 0) throw IllegalStateException("bộ giải mã bận")  // bỏ khung giữa chừng thì hình vỡ: mở lại từ khung khoá
        c.getInputBuffer(i)!!.apply { clear(); put(b) }
        c.queueInputBuffer(i, 0, b.size, pts, flags)
        pts += 16_666
    }

    @Synchronized
    fun release() {
        running = false
        codec?.let { runCatching { it.stop() }; runCatching { it.release() } }
        codec = null
    }
}
