# Remote Desk

Điều khiển PC Windows từ iPhone, kiểu Moonlight: hình mã hoá bằng card đồ hoạ (HEVC/H.264), độ trễ thấp, keymap cho game.
Xem và điều khiển được cả iPhone đã jailbreak có cài TrollVNC, từ PC hoặc từ một iPhone khác.

<p align="center">
  <img src="docs/pc-dang-phat.png" width="640" alt="Cửa sổ Remote Desk trên PC đang phát tới iPhone: 60 khung/s, 1920×1080, mã hoá HEVC bằng card NVIDIA">
</p>
<p align="center">
  <img src="docs/iphone-dieu-khien.png" width="640" alt="App iPhone lúc điều khiển: bảng kính nổi bên trái có nút nhanh và chất lượng hình, nút keymap trên hình">
</p>

**Tải bản dựng sẵn ở mục [Releases](../../releases)**, không cần build.

## Gồm những gì

| Phần | Mô tả |
|---|---|
| `remote_host.cpp` | App máy chủ trên PC (C++ thuần Win32). Chụp màn hình DXGI, mã hoá NVENC/QSV qua Media Foundation, WebSocket qua TLS (Schannel), ghép iPhone bằng mã QR, đăng nhập bằng tài khoản (PBKDF2 + khoá thiết bị), bitrate tự điều chỉnh, mở cổng router bằng UPnP, tên miền riêng (DDNS), chuyển file với iPhone, tự cập nhật, xem và điều khiển iPhone có TrollVNC (RFB, mã hoá Tight + JPEG). Giao diện có thanh bên như Cài đặt của Windows 11, sáng/tối theo Windows. |
| `ios/` | App iPhone (SwiftUI, iOS 15+, kính lỏng trên iOS 26). Giải mã phần cứng, quét mã QR trên PC, tự tìm PC trong mạng, tự chọn đường LAN / Internet. Keymap có sẵn cho Minecraft, CS2, Valorant, PUBG, Genshin, Star Rail, ZZZ, Wuthering Waves, Roblox, GTA V, MOBA (cần di chuyển, liên thanh, kéo để ngắm, con quay, nút "Chuột" bấm tại chỗ). Bảng điều khiển nổi: chất lượng hình, keymap, con quay, gửi file. Điều khiển iPhone/iPad khác có TrollVNC. |
| `android/` | App Android TV / Google TV (Kotlin, Android 8+): xem và điều khiển PC bằng chuột, bàn phím cắm vào TV (chuột bắt kiểu Moonlight, gửi chuyển động tương đối), giải mã phần cứng HEVC/H.264. |
| `remote_desktop.html` | Bản cho Safari (WebCodecs), PC tự phục vụ ở `https://<IP PC>:8443`. |

## Dùng lần đầu

1. Trên PC: chạy bộ cài `RemoteDesk-Windows-*-Setup.exe` (không cần quyền quản trị; hoặc giải nén bản zip), mở Remote Desk, tạo tài khoản, cho phép qua Windows Firewall.
2. Trên iPhone: cài `RemoteDesk-iOS-*-unsigned.ipa` bằng Sideloadly (Apple ID của bạn).
3. Trên PC, trang **Tổng quan**, bấm **Ghép iPhone bằng mã QR**. Trên iPhone bấm **Quét mã QR trên PC** (hoặc nút **+** góc trên, hoặc quét bằng app Camera). Không cần nhập IP hay mật khẩu. Lần sau chỉ cần chạm vào PC trong danh sách, ở nhà hay ở ngoài.

<p align="center">
  <img src="docs/pc-tong-quan.png" width="520" alt="Trang Tổng quan trên PC: Sẵn sàng kết nối, nút Ghép iPhone bằng mã QR, tài khoản và thiết bị đã đăng nhập">
  <img src="docs/iphone-ghep.png" width="200" alt="App iPhone lần đầu mở: Ghép PC đầu tiên, nút Quét mã QR trên PC">
</p>

Các lần sau, mở app là thấy danh sách máy. Chấm xanh nghĩa là PC đang ở cùng mạng; vuốt sang trái để quên một máy.

<p align="center">
  <img src="docs/iphone-danh-sach.png" width="220" alt="Danh sách máy trên iPhone, bản sáng: PC trong mạng có chấm xanh, PC ở xa, iPhone có TrollVNC">
  <img src="docs/iphone-danh-sach-toi.png" width="220" alt="Danh sách máy trên iPhone, bản tối">
</p>

## Chất lượng hình

Đổi độ phân giải, khung hình, bitrate và mã hoá ở trang **Chất lượng hình** trên PC, hoặc trong bảng điều khiển trên iPhone. Đổi là thấy ngay, không phải kết nối lại.

<p align="center">
  <img src="docs/pc-chat-luong.png" width="520" alt="Trang Chất lượng hình trên PC: độ phân giải, khung hình, bitrate, mã hoá H.264 hoặc HEVC">
</p>

## Dùng ở ngoài

- Trên PC, trang **Truy cập từ xa**: bật **Từ Internet**. Router/modem phải chuyển cổng TCP 8443 về PC (PC tự mở cổng trên router có UPnP; modem nhà mạng thường phải làm tay một lần).
- Đặt **Tên miền riêng** (DDNS) để IP nhà đổi vẫn vào được. Tạo miễn phí ở [duckdns.org](https://www.duckdns.org), điền tên + token, PC tự cập nhật. Modem đã có DDNS thì chỉ cần điền tên.
- Ở xa và chưa ghép bằng mã QR: trên iPhone bấm **+** > **Thêm PC bằng địa chỉ**, nhập tên miền và tài khoản của PC.

## Trên TV (Android TV / Google TV)

1. Chép `RemoteDesk-AndroidTV-*.apk` vào USB, cắm vào TV và cài bằng trình quản lý tệp (cho phép cài app ngoài cửa hàng).
2. Mở Remote Desk trên TV: PC trong cùng mạng tự hiện ra. Lần đầu đăng nhập bằng tài khoản của PC, lần sau vào thẳng.
3. Cắm chuột, bàn phím (USB hoặc Bluetooth) vào TV để điều khiển PC. Nút Quay lại của remote bấm 2 lần để thoát.
4. Tay cầm (USB hoặc Bluetooth): app tự nhận, trên PC thành tay cầm Xbox. PC cần driver [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases). Vào PC là mở màn chọn game (game Steam, Epic, Steam Big Picture); Select + Start để mở lại.
5. TV làm màn hình thứ 2 của PC: cài một driver màn hình ảo có chữ ký (ví dụ Virtual Display Driver) để Windows có thêm màn hình, rồi bật "TV làm màn hình thứ 2" trên TV hoặc chọn "Màn hình phát: Thứ 2" trên PC.

## Điều khiển PC từ máy tính khác

Mở Edge hoặc Chrome, vào `https://<IP PC>:8443`, cho qua cảnh báo chứng chỉ và đăng nhập. Bấm vào hình để chuột và bàn phím điều khiển PC kia (cả Win, Alt+Tab khi toàn màn hình); giữ Esc để thả chuột.

## Mạng và bảo mật

- Kênh điều khiển dùng TLS 1.3 (TLS 1.2 cho máy cũ), chứng chỉ PC được ghim trên iPhone và TV.
- App iPhone nhận hình qua UDP mã hoá AES-256-GCM từng gói, kèm 20% gói dư Reed-Solomon: 4G rớt vài gói vẫn không giật. UDP bị chặn thì tự dùng TCP. Ở ngoài, modem phải chuyển cả TCP và UDP 8443.
- Tailscale: cài Tailscale trên PC và iPhone (cùng tài khoản) là vào được từ mọi nơi mà không cần mở cổng. App thử mọi địa chỉ của PC cùng lúc và dùng đường thông đầu tiên.

## Chuyển file

- iPhone → PC: trong lúc điều khiển, mở bảng bằng nút nhỏ giữa mép trên, chọn **Gửi ảnh** hoặc **Gửi tệp**. File nằm trong thư mục **Tải về\Remote Desk** của PC.
- PC → iPhone: trang **Chuyển file** > **Chọn file…**, hoặc kéo file thả vào cửa sổ. iPhone tự tải về app **Tệp > Trên iPhone > Remote Desk > Nhận từ PC**, có nút Chia sẻ để lưu vào Ảnh.

## Điều khiển iPhone có TrollVNC

Cho iPhone/iPad đã jailbreak và cài [TrollVNC](https://github.com/owngoal-dev/TrollVNC), cùng mạng Wi‑Fi. Nên đặt mật khẩu VNC trong Cài đặt > TrollVNC.

- Trên PC: trang **iPhone (TrollVNC)** > **Điều khiển** (PC tự tìm iPhone qua Bonjour). Chuột trái là chạm, chuột phải là nút Home, chuột giữa là nút nguồn, cuộn chuột là vuốt, Ctrl + phím thành Command + phím.
- Trên một iPhone khác: mục **iPhone (TrollVNC)** trong danh sách, hoặc **+** > **Thêm iPhone (TrollVNC)**. Nút Home, bàn phím và nút nguồn ở nút nhỏ giữa mép trên.

<p align="center">
  <img src="docs/pc-trollvnc.png" width="520" alt="Trang iPhone (TrollVNC) trên PC: nút Điều khiển và bảng phím chuột tương ứng chạm, nút Home, nút nguồn">
</p>

## Cập nhật

- PC (bản cài bằng bộ cài): tự kiểm tra bản mới mỗi 6 giờ, tự tải và cài khi không có ai đang điều khiển, rồi tự mở lại. Muốn chỉ báo mà không tự cài: thêm `[app]` `autoupdate=0` vào `remote_settings.ini`.
- iPhone: app báo khi có bản mới. Cài bằng AltStore hoặc SideStore thì thêm nguồn `https://github.com/ductruongvu23/remote-desk/releases/latest/download/altstore.json` một lần (hoặc bấm **Thêm nguồn** trong app), các bản sau tự cập nhật.

## Tự build

- PC (MSYS2 UCRT64, `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-nsis mingw-w64-ucrt-x86_64-zlib`): `VERSION=1.2.3 bash build_host.sh` (bỏ `VERSION` thì là bản dev, không tự cập nhật), kiểm tra bằng `remote_host.exe --self-test`; bộ cài: `makensis -DVERSION=1.2.3 installer.nsi`.
- iPhone (Mac có Xcode 26+): `bash ios/build.sh` ra IPA chưa ký; `bash ios/build.sh --test` chạy self-test trên Simulator và chụp ảnh giao diện vào `ios/build/shots`. Hoặc mở `ios/RemoteDesk.xcodeproj`, chọn Team rồi Run.
- Phát hành: `git tag v1.2.3 && git push origin v1.2.3`. GitHub Actions build cả hai và tạo Release.
