import AVFoundation
import QuartzCore

/// Tiếng của PC: 48 kHz, 2 kênh, 16 bit, mỗi gói ~10 ms nối đuôi nhau, byte đầu là cờ. Cạn thì chèn 40 ms im lặng cho khỏi rè,
/// dồn quá 150 ms thì bỏ bớt để tiếng không trễ dần so với hình.
final class Speaker {
    static let flag: UInt8 = 4
    static let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!
    private let q = DispatchQueue(label: "vn.vdt.remotedesk.speaker", qos: .userInteractive)  // mọi thứ dưới đây chỉ dùng trên hàng đợi này
    private let engine = AVAudioEngine(), node = AVAudioPlayerNode()
    private var queued = 0, retryAt = 0.0

    func play(_ packet: Data) {
        q.async { [self] in
            guard engine.isRunning || start(), queued < 7_200, let b = Self.buffer(packet) else { return }
            if queued == 0, let silence = Self.buffer(Data(count: 1 + 1_920 * 4)) { schedule(silence) }
            schedule(b)
        }
    }

    func stop() {
        q.async { [self] in
            guard engine.isRunning else { return }
            node.stop()
            engine.stop()
            try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
        }
    }

    private func schedule(_ b: AVAudioPCMBuffer) {
        let n = Int(b.frameLength)
        queued += n
        node.scheduleBuffer(b) { [weak self] in self?.q.async { self?.queued -= n } }
    }

    /// Mở lần đầu, và mở lại sau cuộc gọi hay khi cắm, rút tai nghe (hệ thống tự dừng engine).
    private func start() -> Bool {
        guard CACurrentMediaTime() > retryAt else { return false }
        retryAt = CACurrentMediaTime() + 1
        let s = AVAudioSession.sharedInstance()
        try? s.setCategory(.playback, options: .mixWithOthers)  // có tiếng cả khi gạt nút im lặng, không tắt nhạc đang nghe
        try? s.setPreferredIOBufferDuration(0.01)
        try? s.setActive(true)
        if node.engine == nil { engine.attach(node) }
        node.stop()  // trả lại các gói còn xếp hàng
        engine.connect(node, to: engine.mainMixerNode, format: Self.format)
        guard (try? engine.start()) != nil else { return false }
        node.play()
        return true
    }

    static func buffer(_ packet: Data) -> AVAudioPCMBuffer? {
        let n = (packet.count - 1) / 4
        guard n > 0, let b = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(n)), let out = b.floatChannelData else { return nil }
        b.frameLength = AVAudioFrameCount(n)
        packet.dropFirst().withUnsafeBytes { p in
            for i in 0..<n * 2 { out[i & 1][i >> 1] = Float(Int16(littleEndian: p.loadUnaligned(fromByteOffset: i * 2, as: Int16.self))) / 32_768 }
        }
        return b
    }
}
