import Network
import SwiftUI

/// Màn hình đầu: mỗi PC là một màn hình mang hình nền của nó, đang tắt thì xám và tối. PC đã lưu và PC đang thấy trong mạng
/// gộp theo tên. Chạm là vào; nút + để thêm máy; chưa có PC nào thì hướng dẫn ghép bằng mã QR.
struct ContentView: View {
    @StateObject private var store = HostStore()
    @StateObject private var discovery = Discovery()
    @StateObject private var rfb = Discovery(type: "_rfb._tcp")
    @StateObject private var vncStore = VNCStore()
    @StateObject private var walls = Walls()
    @State private var vnc: VNCClient?
    @State private var addingVNC = false
    @State private var vncAddress = ""
    @State private var vncPass = ""
    @State private var pendingVNC: VNCTarget?  // mở sau khi sheet đóng hẳn
    @State private var active: Session?
    @State private var loginTarget: SavedHost?
    @State private var form: LoginForm?
    @State private var pending: (host: SavedHost, password: String)?  // mở phiên sau khi sheet đóng hẳn
    @State private var user = ""
    @State private var pass = ""
    @State private var address = ""
    @State private var resolving: String?
    @State private var error: String?
    @State private var scanning = false
    @State private var settings = false
    @State private var scanned: URL?
    @State private var newVersion: String?
    @State private var updateNote: String?  // kết quả lần bấm "Kiểm tra cập nhật"
    @State private var reachable: [String: String?] = [:]  // PC đã lưu -> địa chỉ đang thông (Tailscale, IP công khai...)

    private var pcs: [Machine<SavedHost, NWBrowser.Result>] {
        Machine.merge(store.hosts, discovery.found, name: \.name, address: \.address, foundName: Discovery.name)
    }
    private var phones: [Machine<VNCTarget, NWBrowser.Result>] {
        Machine.merge(vncStore.targets, rfb.found, name: \.name, address: \.address, foundName: Discovery.name)
    }

    var body: some View {
        NavigationView {
            machines
                .navigationTitle("Máy tính")
                .toolbar {
                    ToolbarItem(placement: .navigationBarLeading) {
                        Button { settings = true } label: { Image(systemName: "gearshape") }.accessibilityLabel("Cài đặt")
                    }
                    ToolbarItem(placement: .primaryAction) {
                        Menu {
                            Button { scanning = true } label: { Label("Quét mã QR", systemImage: "qrcode.viewfinder") }
                            Button { form = .add } label: { Label("Thêm PC bằng địa chỉ", systemImage: "network") }
                            Button { addingVNC = true } label: { Label("Thêm iPhone (TrollVNC)", systemImage: "iphone") }
                        } label: {
                            Image(systemName: "plus")
                        }
                        .accessibilityLabel("Thêm máy")
                    }
                }
        }
        .navigationViewStyle(.stack)
        .background(Color.clear.sheet(isPresented: $settings) {  // mỗi sheet gắn riêng: iOS 15 không mở được hai sheet gắn trên cùng một view
            SettingsView(newVersion: newVersion, updateNote: updateNote) { Task { await checkUpdate(manual: true) } }
        })
        .background(Color.clear
            .fullScreenCover(item: $vnc) { c in VNCView(client: c) { vnc = nil } }
            .sheet(isPresented: $addingVNC, onDismiss: {
                if let t = pendingVNC { pendingVNC = nil; openVNC(t, password: vncPass) }
                vncPass = ""
            }) { addVNC })
        .alert("Không kết nối được", isPresented: Binding(get: { error != nil }, set: { if !$0 { error = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(error ?? "") }
        .fullScreenCover(item: $active) { s in
            StreamView(session: s, pic: walls.pics[s.host.address]) {
                active = nil
                walls.again(s.host.address)
                walls.load(store.hosts)
                probe()  // lấy hình nền ngay sau lần vào đầu tiên
            }
        }
        .sheet(isPresented: $scanning, onDismiss: {  // mở phiên sau khi sheet đóng hẳn, không thì fullScreenCover không hiện
            if let u = scanned { scanned = nil; pair(u) }
        }) { scanner }
        .onOpenURL(perform: pair)  // quét bằng app Camera: iOS mở remotedesk://pair?... vào thẳng app
        .onAppear {
            discovery.start()
            rfb.start()
            walls.load(store.hosts)
            // tests/ios_test.py: mở app kèm nội dung mã QR, như vừa quét
            if let i = CommandLine.arguments.firstIndex(of: "--pair"), let u = CommandLine.arguments.dropFirst(i + 1).first.flatMap({ URL(string: $0) }) { pair(u) }
        }
        .task { await checkUpdate(manual: false) }
        .task {  // trạng thái trực tuyến: mở thử cổng của mọi địa chỉ PC đã lưu, 15 giây một lần
            while !Task.isCancelled {
                probe()
                try? await Task.sleep(nanoseconds: 15_000_000_000)
            }
        }
    }

    private var machines: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 28) {
                if let newVersion {
                    UpdateRow(version: newVersion).padding(16).frame(maxWidth: .infinity, alignment: .leading)
                        .background(Color(UIColor.secondarySystemGroupedBackground), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                }
                if pcs.isEmpty { FirstPC(scan: { scanning = true }, add: { form = .add }) }
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 280), spacing: 20)], alignment: .leading, spacing: 22) {
                    ForEach(pcs) { m in
                        let on = m.found != nil || online(m.saved) != false
                        Button { tap(m) } label: {
                            MachineTile(name: m.name, state: state(m), busy: resolving == m.name) {
                                Monitor(on: on) { Wallpaper(pic: m.saved.flatMap { walls.pics[$0.address] }, name: m.name, on: on) }
                            }
                        }
                        .buttonStyle(.plain)
                        .contextMenu { forget(m.saved) }
                    }
                }
                if !phones.isEmpty {
                    VStack(alignment: .leading, spacing: 14) {
                        Text("iPhone khác").font(.title2.weight(.bold)).accessibilityAddTraits(.isHeader)
                        ForEach(phones) { m in
                            Button { tapVNC(m) } label: { PhoneRow(name: m.name, on: m.found != nil, busy: resolving == m.name) }
                                .buttonStyle(.plain)
                                .contextMenu { forgetVNC(m.saved) }
                        }
                        Text("Máy đã jailbreak và bật TrollVNC, cùng mạng Wi‑Fi. Nút Home, bàn phím và nút nguồn ở nút nhỏ giữa mép trên.")
                            .font(.footnote).foregroundStyle(Theme.slate)
                    }
                }
                if !store.hosts.isEmpty { Text("Giữ lâu một máy để quên nó.").font(.footnote).foregroundStyle(Theme.slate) }
            }
            .padding(.horizontal, 16)  // thẳng hàng với tiêu đề
            .padding(.vertical, 8)
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .background(Theme.desk.ignoresSafeArea())
        .sheet(item: $form, onDismiss: {
            if let p = pending { pending = nil; start(p.host, password: p.password) }
        }) { f in
            LoginSheet(title: f == .add ? "Thêm PC bằng địa chỉ" : "Đăng nhập",
                       message: f == .add
                           ? "Ở xa không quét được mã QR thì nhập tên miền riêng đặt trên cửa sổ PC (hoặc IP nhà) và tài khoản của PC."
                           : "Tài khoản tạo trên cửa sổ Remote Desk ở \(loginTarget?.name ?? "PC").",
                       address: f == .add ? $address : nil, user: $user, pass: $pass) {
                if f == .add {
                    let a = SavedHost.normalize(address)
                    pending = (SavedHost(name: a, address: a, user: user), pass)
                    address = ""
                } else if var h = loginTarget {
                    h.user = user
                    pending = (h, pass)
                }
                pass = ""
                form = nil
            } cancel: {
                pass = ""
                form = nil
            }
        }
    }

    private func checkUpdate(manual: Bool) async {
        if manual { updateNote = "Đang kiểm tra…" }
        guard let v = await AppUpdate.latest() else {
            if manual { updateNote = "Không hỏi được GitHub" }
            return
        }
        if AppUpdate.newer(v, than: AppUpdate.current) { newVersion = v } else if manual { updateNote = "Đã là bản mới nhất" }
    }

    /// Mở thử mọi địa chỉ của PC đã lưu; PC đang bật thì hỏi luôn hình nền.
    private func probe() {
        for h in store.hosts {
            Session.firstReachable(h.candidates(onWiFi: true), timeout: 4) { via in
                reachable[h.address] = .some(via)
                if let via { Task { await walls.refresh(h, via: via) } }
            }
        }
    }

    /// true thông, false không thông, nil chưa thử
    private func online(_ h: SavedHost?) -> Bool? {
        guard let h, let r = reachable[h.address] else { return nil }
        return r != nil
    }

    private func state(_ m: Machine<SavedHost, NWBrowser.Result>) -> String {
        if m.found != nil { return m.saved == nil ? "Đang bật, chưa đăng nhập" : "Đang bật" }
        guard let h = m.saved, let r = reachable[h.address] else { return "Đang kiểm tra…" }
        guard let via = r else { return "Đang tắt hoặc mất mạng" }
        switch SavedHost.kind(via) {
        case .lan: return "Đang bật"
        case .tailscale: return "Đang bật, qua Tailscale"
        case .internet: return "Đang bật, qua Internet"
        }
    }

    @ViewBuilder private func forget(_ h: SavedHost?) -> some View {
        if let h {
            Button(role: .destructive) {
                store.hosts.removeAll { $0.address == h.address }
                Keychain.delete(h.address)  // khoá thiết bị cũ: quên là phải đăng nhập lại
                walls.forget(h.address)
            } label: {
                Label("Quên PC này", systemImage: "trash")
            }
        }
    }

    @ViewBuilder private func forgetVNC(_ t: VNCTarget?) -> some View {
        if let t {
            Button(role: .destructive) {
                vncStore.targets.removeAll { $0.address == t.address }
                Keychain.delete("vnc:" + t.address)
            } label: {
                Label("Quên iPhone này", systemImage: "trash")
            }
        }
    }

    private var scanner: some View {
        NavigationView {
            Group {
                if #available(iOS 16, *), QRScanner.available {
                    QRScanner { scanned = $0; scanning = false }.ignoresSafeArea()
                } else {
                    Text("Không quét được trong app (cần iOS 16 và quyền camera). Mở app Camera của iPhone, quét mã trên PC rồi chạm thông báo: Remote Desk tự mở và vào thẳng.")
                        .font(.body).foregroundStyle(Theme.slate).padding(28)
                }
            }
            .navigationTitle("Quét mã QR trên PC")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { ToolbarItem(placement: .cancellationAction) { Button("Huỷ") { scanning = false } } }
        }
        .navigationViewStyle(.stack)
    }

    private var addVNC: some View {
        NavigationView {
            Form {
                Section {
                    TextField("IP iPhone, ví dụ 192.168.0.101", text: $vncAddress).keyboardType(.numbersAndPunctuation)
                        .textInputAutocapitalization(.never).autocorrectionDisabled()
                    SecureField("Mật khẩu VNC (bỏ trống nếu không đặt)", text: $vncPass)
                } footer: { Text("Xem IP ở Cài đặt > TrollVNC trên iPhone kia. Cổng mặc định 5901.") }
            }
            .navigationTitle("Thêm iPhone (TrollVNC)")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Huỷ") { addingVNC = false } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Kết nối") {
                        let a = VNCTarget.normalize(vncAddress)
                        pendingVNC = VNCTarget(name: a, address: a)
                        addingVNC = false
                    }
                    .disabled(vncAddress.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }
        }
        .navigationViewStyle(.stack)
        .sheetStyle()
    }

    /// Có trong mạng thì hỏi lại địa chỉ (IP trong nhà có thể đã đổi), không thì dùng các địa chỉ đã lưu.
    private func tap(_ m: Machine<SavedHost, NWBrowser.Result>) {
        if let f = m.found { pick(f) } else if let h = m.saved { open(h) }
    }

    private func tapVNC(_ m: Machine<VNCTarget, NWBrowser.Result>) {
        if let f = m.found { pickVNC(f) } else if let t = m.saved { openVNC(t) }
    }

    private func pickVNC(_ r: NWBrowser.Result) {
        let name = Discovery.name(r)
        resolving = name
        Discovery.resolve(r.endpoint) { addr in
            resolving = nil
            guard let addr else { error = "Không tìm được địa chỉ iPhone này. Thêm bằng IP trong Cài đặt > TrollVNC."; return }
            openVNC(VNCTarget(name: name, address: addr))
        }
    }

    private func openVNC(_ t: VNCTarget, password: String? = nil) {
        guard !VNCTarget.isSelf(t.address) else {
            error = "Đây là chính iPhone này. TrollVNC chỉ điều khiển được từ máy khác (PC hoặc iPhone/iPad khác)."
            return
        }
        let c = VNCClient(target: t, password: password.flatMap { $0.isEmpty ? nil : $0 } ?? Keychain.get("vnc:" + t.address))
        c.onConnected = { vncStore.upsert($0) }  // chỉ lưu khi đã vào được
        vnc = c
    }

    private func pick(_ r: NWBrowser.Result) {
        let name = Discovery.name(r)
        resolving = name
        Discovery.resolve(r.endpoint) { addr in
            resolving = nil
            guard let addr else { error = "Kiểm tra iPhone và PC cùng mạng, hoặc thêm PC bằng địa chỉ IP."; return }
            var h = store.hosts.first { $0.address == addr || ($0.addresses ?? []).contains(addr) }
                ?? SavedHost(name: name, address: addr)
            h.name = name
            open(h)
        }
    }

    /// Đã có khoá thiết bị thì vào thẳng, chưa có thì hỏi tài khoản.
    private func open(_ h: SavedHost) {
        if Keychain.get(h.address) != nil {
            start(h)
        } else {
            loginTarget = h
            user = h.user ?? ""
            form = .login
        }
    }

    /// Mã QR trên PC: lưu địa chỉ + chứng chỉ trong mã, vào bằng mã dùng một lần thay cho mật khẩu.
    private func pair(_ url: URL) {
        guard active == nil, let p = SavedHost.pair(url) else { return }
        var h = p.host
        h.user = store.hosts.first { $0.address == h.address }?.user
        start(h, pairCode: p.code)
    }

    private func start(_ h: SavedHost, password: String? = nil, pairCode: String? = nil) {
        let s = Session(host: h, password: password, pairCode: pairCode)
        s.onHostUpdate = { store.upsert($0) }  // chỉ lưu máy chủ khi PC đã nhận đăng nhập
        active = s
    }
}

/// Máy trong danh sách: bản đã lưu và/hoặc bản đang thấy trong mạng (Bonjour), gộp theo tên.
struct Machine<Saved, Found>: Identifiable {
    let id: String
    let name: String
    let saved: Saved?
    let found: Found?

    static func merge(_ saved: [Saved], _ found: [Found], name: (Saved) -> String, address: (Saved) -> String,
                      foundName: (Found) -> String) -> [Machine] {
        var left = found
        var out = saved.map { s -> Machine in
            let i = left.firstIndex { foundName($0) == name(s) }
            return Machine(id: address(s), name: name(s), saved: s, found: i.map { left.remove(at: $0) })
        }
        out += left.map { Machine(id: "mdns:" + foundName($0), name: foundName($0), saved: nil, found: $0) }
        return out
    }
}

enum LoginForm: Identifiable {
    case login, add
    var id: Self { self }
}

/// Đăng nhập (kèm địa chỉ PC khi thêm bằng tay) dạng sheet: ô nhập trong alert chỉ có từ iOS 16.
struct LoginSheet: View {
    let title: String
    let message: String
    var address: Binding<String>? = nil
    @Binding var user: String
    @Binding var pass: String
    var submit: () -> Void
    var cancel: () -> Void

    var body: some View {
        NavigationView {
            Form {
                Section {
                    if let address {
                        TextField("IP hoặc tên miền, ví dụ nha.duckdns.org", text: address).keyboardType(.URL)
                            .textInputAutocapitalization(.never).autocorrectionDisabled()
                    }
                    TextField("Tên đăng nhập", text: $user).textInputAutocapitalization(.never).autocorrectionDisabled()
                    SecureField("Mật khẩu", text: $pass)
                } footer: { Text(message) }
            }
            .navigationTitle(title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Huỷ", action: cancel) }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Đăng nhập", action: submit).disabled(pass.isEmpty || address?.wrappedValue.isEmpty == true)
                }
            }
        }
        .navigationViewStyle(.stack)
        .sheetStyle()
    }
}

/// Chưa có PC nào: một màn hình tắt, việc đầu tiên là ghép bằng mã QR (hoặc nhập địa chỉ khi ở xa).
struct FirstPC: View {
    var scan: () -> Void
    var add: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Monitor(on: false) {
                LinearGradient(colors: [Color(UIColor(hex: 0x2A3038)), Color(UIColor(hex: 0x14181C))], startPoint: .topLeading, endPoint: .bottomTrailing)
                    .overlay(Image(systemName: "qrcode.viewfinder").font(.system(size: 60, weight: .ultraLight)).foregroundStyle(.white.opacity(0.8)))
            }
            .frame(maxWidth: 420)
            .accessibilityHidden(true)
            Text("Ghép PC đầu tiên").font(.title2.weight(.bold)).padding(.top, 8)
            Text("Trên PC mở Remote Desk, bấm \"Ghép iPhone bằng mã QR\" rồi quét. Không cần nhập IP hay mật khẩu.")
                .foregroundStyle(Theme.slate)
            HStack(spacing: 12) {
                Button("Quét mã QR", action: scan).primaryStyle()
                Button("Nhập địa chỉ", action: add).secondaryStyle()
            }
            .controlSize(.large)
            .padding(.vertical, 6)
            HStack(spacing: 8) {
                ProgressView()
                Text("Đang tìm PC trong mạng…")
            }
            .font(.footnote)
            .foregroundStyle(Theme.slate)
        }
    }
}

/// Một PC: màn hình của nó, bên dưới là tên và tình trạng.
struct MachineTile<Screen: View>: View {
    let name: String
    let state: String
    let busy: Bool
    @ViewBuilder let screen: Screen

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            screen
            HStack(spacing: 8) {
                Text(name).font(.headline).foregroundStyle(Theme.ink).lineLimit(1).layoutPriority(1)
                Spacer(minLength: 0)
                if busy { ProgressView() } else { Text(state).font(.subheadline).foregroundStyle(Theme.slate).lineLimit(1) }
            }
        }
        .contentShape(Rectangle())
        .accessibilityElement(children: .combine)
        .accessibilityHint("Chạm để kết nối")
    }
}

/// iPhone, iPad khác bật TrollVNC: điện thoại nhỏ tô màu theo tên, tên, tình trạng.
struct PhoneRow: View {
    let name: String
    let on: Bool
    let busy: Bool

    var body: some View {
        HStack(spacing: 14) {
            Wallpaper(pic: nil, name: name, on: on)
                .frame(width: 30, height: 60)
                .clipShape(RoundedRectangle(cornerRadius: 6, style: .continuous))
                .padding(3)
                .background(Theme.bezel, in: RoundedRectangle(cornerRadius: 9, style: .continuous))
            VStack(alignment: .leading, spacing: 3) {
                Text(name).font(.headline).foregroundStyle(Theme.ink).lineLimit(1)
                Text(on ? "Đang bật" : "Không thấy trong mạng").font(.subheadline).foregroundStyle(Theme.slate)
            }
            Spacer(minLength: 8)
            if busy { ProgressView() }
        }
        .contentShape(Rectangle())
        .accessibilityElement(children: .combine)
        .accessibilityHint("Chạm để kết nối")
    }
}

/// Báo bản mới: tải IPA ký lại bằng Sideloadly, hoặc thêm nguồn một lần để AltStore/SideStore tự cập nhật các bản sau.
struct UpdateRow: View {
    let version: String

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Label("Có bản mới \(version)", systemImage: "arrow.down.circle.fill").font(.headline)
            Text("Bạn đang dùng \(AppUpdate.current). Cài bằng AltStore hoặc SideStore thì thêm nguồn một lần, các bản sau tự cập nhật.")
                .font(.subheadline)
                .foregroundStyle(Theme.slate)
            HStack(spacing: 16) {
                Link("Tải bản mới", destination: AppUpdate.page).primaryStyle()
                Menu("Thêm nguồn") {
                    if let u = AppUpdate.addSource("altstore") { Link("AltStore", destination: u) }
                    if let u = AppUpdate.addSource("sidestore") { Link("SideStore", destination: u) }
                }
                .font(.subheadline)
            }
        }
        .padding(.vertical, 6)
    }
}

/// Cài đặt dùng chung cho mọi PC (cùng khoá UserDefaults với Session, áp dụng từ lần kết nối sau; trong lúc điều khiển
/// vẫn chỉnh được ở bảng bên trái), phiên bản và cập nhật.
struct SettingsView: View {
    let newVersion: String?
    let updateNote: String?  // kết quả lần bấm "Kiểm tra cập nhật"
    var checkUpdate: () -> Void
    @Environment(\.dismiss) private var dismiss
    @AppStorage("sensitivity") private var sensitivity = 2.2
    @AppStorage("lookSens") private var lookSens = 1.5
    @AppStorage("keysHidden") private var keysHidden = false
    @AppStorage("keyFade") private var keyFade = 0.15
    @AppStorage("stats") private var stats = StatsStyle.full
    @AppStorage("barFade") private var barFade = 0.0
    @AppStorage("sideRails") private var sideRails = true
    @AppStorage("gyro") private var gyro = GyroMode.off
    @AppStorage("gyroSens") private var gyroSens = 1.0
    @AppStorage("gyroInvertY") private var gyroInvertY = false
    @State private var confirmReset = false

    var body: some View {
        NavigationView {
            form
                .navigationTitle("Cài đặt")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { ToolbarItem(placement: .confirmationAction) { Button("Xong") { dismiss() } } }
        }
        .navigationViewStyle(.stack)
    }

    private var form: some View {
        Form {
            Section {
                if let newVersion { UpdateRow(version: newVersion) } else {
                    Button(action: checkUpdate) {
                        HStack {
                            Text("Kiểm tra cập nhật")
                            Spacer()
                            if let updateNote { Text(updateNote).foregroundStyle(Theme.slate) }
                        }
                    }
                }
                LabeledRow("Phiên bản", value: AppUpdate.current)
                Link("Tải bản cho PC và TV", destination: AppUpdate.page)
            } header: { Text("Ứng dụng") } footer: {
                Text("App trên PC tự cập nhật khi có bản mới. File PC gửi xuống nằm trong app Tệp > Trên iPhone > Remote Desk > Nhận từ PC.")
            }
            Section {
                SliderRow(title: "Độ nhạy trackpad", value: String(format: "%.1f×", sensitivity), v: $sensitivity, range: 0.5...6)
                SliderRow(title: "Độ nhạy camera (vuốt xoay)", value: String(format: "%.1f×", lookSens), v: $lookSens, range: 0.3...6)
            } header: { Text("Chạm và chuột") }
            Section {
                Toggle("Hiện nút keymap", isOn: Binding(get: { !keysHidden }, set: { keysHidden = !$0 }))
                SliderRow(title: "Độ mờ nút", value: "\(Int(keyFade * 100))%", v: $keyFade, range: 0...0.9)
            } header: { Text("Nút keymap") } footer: {
                Text("Hồ sơ keymap theo game và vị trí nút chỉnh trong lúc điều khiển: bảng bên trái > Sửa keymap.")
            }
            Section {
                Picker("Thông số", selection: $stats) {
                    ForEach(StatsStyle.allCases, id: \.self) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                SliderRow(title: "Độ mờ nút nổi và thông số", value: "\(Int(barFade * 100))%", v: $barFade, range: 0...0.9)
                Toggle("Đặt thông số và nút ở hai dải đen bên hình", isOn: $sideRails)
            } header: { Text("Trên màn hình điều khiển") } footer: {
                Text("iPhone màn dài xem hình 16:9 thì hai bên còn dải đen: thông số nằm bên trái, nút mở bảng, bàn phím, ẩn phím nằm bên phải, không che hình.")
            }
            Section {
                Picker("Con quay", selection: $gyro) {
                    ForEach(GyroMode.allCases, id: \.self) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                SliderRow(title: "Độ nhạy", value: String(format: "%.1f×", gyroSens), v: $gyroSens, range: 0.2...4)
                Toggle("Đảo trục dọc", isOn: $gyroInvertY)
            } header: { Text("Ngắm bằng con quay") }
            Section {
                Button("Khôi phục cài đặt mặc định", role: .destructive) { confirmReset = true }
            } footer: {
                Text("Chất lượng hình (độ phân giải, khung/s, bitrate) lưu trên PC, chỉnh trong lúc điều khiển: bảng bên trái > Chất lượng hình.")
            }
        }
        .confirmationDialog("Khôi phục cài đặt mặc định?", isPresented: $confirmReset, titleVisibility: .visible) {
            Button("Khôi phục", role: .destructive) {
                for k in ["sensitivity", "lookSens", "keysHidden", "keyFade", "stats", "barFade", "sideRails", "gyro", "gyroSens", "gyroInvertY"] {
                    UserDefaults.standard.removeObject(forKey: k)
                }
            }
        }
    }
}
