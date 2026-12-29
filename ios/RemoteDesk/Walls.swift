import CryptoKit
import SwiftUI

/// Hình nền của từng PC. iPhone giữ một bản để lúc PC tắt vẫn nhận ra máy; PC chỉ đưa cho thiết bị có khoá
/// (GET /art?id=wall), PC chạy bản cũ không có thì dùng hai màu theo tên.
@MainActor final class Walls: ObservableObject {
    @Published private(set) var pics: [String: UIImage] = [:]  // theo địa chỉ đã lưu của PC
    private var asked: Set<String> = []  // mỗi lần mở app và mỗi lần vào PC xong chỉ hỏi một lần

    nonisolated static func file(_ address: String) -> URL {
        let name = SHA256.hash(data: Data(address.utf8)).prefix(8).map { String(format: "%02x", $0) }.joined()
        return FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("hinh_nen/\(name).jpg")
    }

    nonisolated static func save(_ d: Data, _ address: String) {
        let f = file(address)
        try? FileManager.default.createDirectory(at: f.deletingLastPathComponent(), withIntermediateDirectories: true)
        try? d.write(to: f)
    }

    func load(_ hosts: [SavedHost]) {
        for h in hosts where pics[h.address] == nil { pics[h.address] = UIImage(contentsOfFile: Self.file(h.address).path) }
    }

    /// PC đang thông ở địa chỉ `via`: hỏi hình nền đang dùng, bằng khoá thiết bị và chỉ khi đúng chứng chỉ đã ghim.
    func refresh(_ h: SavedHost, via: String) async {
        guard let pin = h.certHash, let key = Keychain.get(h.address), let url = URL(string: "https://\(via)/art?id=wall"),
              asked.insert(h.address).inserted else { return }
        var req = URLRequest(url: url, timeoutInterval: 10)
        req.setValue(key, forHTTPHeaderField: "X-Token")
        let s = URLSession(configuration: .ephemeral, delegate: PinnedCert(pin), delegateQueue: nil)
        defer { s.finishTasksAndInvalidate() }
        guard let (d, r) = try? await s.data(for: req) else { asked.remove(h.address); return }  // rớt mạng: lần sau hỏi lại
        let code = (r as? HTTPURLResponse)?.statusCode
        if code == 401 { Keychain.delete(h.address) }  // PC đã thu hồi khoá: lần tới hỏi tài khoản, không thử lại bằng khoá cũ
        guard code == 200, let img = UIImage(data: d) else { return }
        pics[h.address] = img
        Self.save(d, h.address)
    }

    func again(_ address: String) { asked.remove(address) }

    func forget(_ address: String) {
        asked.remove(address)
        pics[address] = nil
        try? FileManager.default.removeItem(at: Self.file(address))
    }

    /// Sắc độ 0..<360 của PC chưa có hình nền, tính theo tên: cùng số với app PC (name_hue) và app TV.
    nonisolated static func hue(_ name: String) -> Int { Int(name.utf8.reduce(UInt32(0)) { $0 &* 31 &+ UInt32($1) } % 360) }
}

/// Chỉ nhận đúng chứng chỉ đã ghim lúc vào PC lần đầu.
private final class PinnedCert: NSObject, URLSessionDelegate {
    private let pin: String
    init(_ pin: String) { self.pin = pin }

    func urlSession(_ session: URLSession, didReceive c: URLAuthenticationChallenge,
                    completionHandler done: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        guard let trust = c.protectionSpace.serverTrust, Session.certHash(trust) == pin else { return done(.cancelAuthenticationChallenge, nil) }
        done(.useCredential, URLCredential(trust: trust))
    }
}

/// Hình nền của một PC, phủ kín khung; PC tắt thì xám và tối.
struct Wallpaper: View {
    let pic: UIImage?
    let name: String
    var on = true

    var body: some View {
        Color.clear
            .overlay {
                if let pic { Image(uiImage: pic).resizable().scaledToFill() } else {
                    let h = Walls.hue(name)
                    LinearGradient(colors: [Color(hue: Double(h) / 360, saturation: 0.45, brightness: 0.62),
                                            Color(hue: Double((h + 25) % 360) / 360, saturation: 0.55, brightness: 0.30)],
                                   startPoint: .top, endPoint: .bottom)
                }
            }
            .clipped()
            .saturation(on ? 1 : 0)
            .colorMultiply(Color(white: on ? 1 : 0.34))
    }
}

/// Màn hình của một máy: viền, hình bên trong, đèn nguồn ở góc.
struct Monitor<Content: View>: View {
    let on: Bool
    @ViewBuilder var content: Content

    var body: some View {
        content
            .aspectRatio(1.7, contentMode: .fit)
            .clipShape(RoundedRectangle(cornerRadius: 6, style: .continuous))
            .padding(6)
            .padding(.bottom, 8)
            .background(Theme.bezel, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
            .overlay(alignment: .bottomTrailing) {
                Capsule().fill(on ? Theme.led : Theme.ledOff).frame(width: 16, height: 3).padding(.trailing, 16).padding(.bottom, 5.5)
            }
    }
}
