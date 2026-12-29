package vn.vdt.remotedesk.tv

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack

/**
 * Tiếng của PC: PCM 48 kHz, 2 kênh, 16 bit, mỗi gói ~10 ms (byte đầu là cờ [FLAG]). Không chờ loa: mạng dồn làm đầy đệm ~100 ms thì
 * bỏ bớt, để tiếng không trễ dần so với hình.
 */
class Sound {
    companion object { const val FLAG: Byte = 4 }

    private var track: AudioTrack? = runCatching {
        AudioTrack.Builder()
            .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
            .setAudioFormat(AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_PCM_16BIT).setSampleRate(48000)
                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
            .setBufferSizeInBytes(maxOf(19200,
                AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)))
            .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
            .build().apply { play() }
    }.getOrNull()

    @Synchronized fun play(packet: ByteArray) {
        track?.write(packet, 1, packet.size - 1, AudioTrack.WRITE_NON_BLOCKING)
    }

    @Synchronized fun release() {
        track?.release()
        track = null
    }
}
