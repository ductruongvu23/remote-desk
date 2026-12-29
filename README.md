# Remote Desk

Điều khiển PC Windows từ iPhone, TV, trình duyệt hoặc một PC khác, kiểu Moonlight: hình mã hoá bằng card đồ hoạ (HEVC/H.264), có tiếng, độ trễ thấp, keymap cho game.
Xem và điều khiển được cả iPhone đã jailbreak có cài TrollVNC, từ PC hoặc từ một iPhone khác.

<p align="center">
  <img src="docs/pc.png" width="700" alt="Trang Máy tính của app Remote Desk trên PC: màn hình lớn là máy này, bên phải là các máy khác, mỗi máy mang hình nền của nó, máy đang tắt thì xám đi">
</p>
<p align="center">
  <img src="docs/tv.png" width="700" alt="App trên Android TV: hình nền của PC đang chọn phủ kín màn hình, bên dưới là hàng các PC">
</p>

Mỗi PC hiện ra thành một màn hình mang đúng hình nền của nó, nên nhìn là biết máy nào. Đèn xanh là đang bật, màn hình xám là đang tắt.

**Tải bản dựng sẵn ở mục [Releases](../../releases)**, không cần build.

## Gồm những gì

| Phần | Mô tả |
|---|---|
| `remote_host.cpp` | App trên PC (C++ thuần Win32): vừa là máy chủ, vừa có cửa sổ điều khiển PC khác. Chụp màn hình DXGI, mã hoá NVENC/QSV qua Media Foundation, WebSocket qua TLS (Schannel), ghép iPhone bằng mã QR, đăng nhập bằng tài khoản (PBKDF2 + khoá thiết bị), bitrate tự điều chỉnh, mở cổng router bằng UPnP, tên miền riêng (DDNS), tiếng của PC (WASAPI), chép dán chung, chuyển file, tự cập nhật, xem và điều khiển iPhone có TrollVNC (RFB, mã hoá Tight + JPEG). Giao diện sáng/tối theo Windows. |
| `ios/` | App iPhone (SwiftUI, iOS 15+, kính lỏng trên iOS 26). Giải mã phần cứng, quét mã QR trên PC, tự tìm PC trong mạng, tự chọn đường LAN / Internet. Keymap có sẵn cho Minecraft, CS2, Valorant, PUBG, Genshin, Star Rail, ZZZ, Wuthering Waves, Roblox, GTA V, MOBA (cần di chuyển, liên thanh, kéo để ngắm, con quay, nút "Chuột" bấm tại chỗ). Bảng điều khiển nổi: chất lượng hình, keymap, con quay, gửi file. Điều khiển iPhone/iPad khác có TrollVNC. |
| `android/` | App Android TV / Google TV (Kotlin, Android 8+): xem và điều khiển PC bằng tay cầm, chuột, bàn phím cắm vào TV (chuột bắt kiểu Moonlight, gửi chuyển động tương đối), giải mã phần cứng HEVC/H.264, xoay hình cho TV treo dọc. |
| `remote_desktop.html` | Bản cho trình duyệt (WebCodecs): Safari trên iPhone, Edge/Chrome trên máy tính. PC tự phục vụ ở `https://<IP PC>:8443`. |
| `tests/` | Thử tự động với một PC giả: trang web, cửa sổ điều khiển PC khác, app TV trên máy ảo Android, app iPhone trên Simulator. |

## Dùng lần đầu

1. Trên PC: chạy bộ cài `RemoteDesk-Windows-*-Setup.exe` (không cần quyền quản trị; hoặc giải nén bản zip), mở Remote Desk, tạo tài khoản, cho phép qua Windows Firewall.
2. Trên iPhone: cài `RemoteDesk-iOS-*-unsigned.ipa` bằng Sideloadly (Apple ID của bạn).
3. Trên PC, trang **Máy tính**, bấm **Ghép iPhone bằng mã QR**. Trên iPhone bấm **Quét mã QR** (hoặc quét bằng app Camera). Không cần nhập IP hay mật khẩu. Lần sau chỉ cần chạm vào PC đó, ở nhà hay ở ngoài.

<p align="center">
  <img src="docs/iphone-ghep.png" width="220" alt="App iPhone lần đầu mở: Ghép PC đầu tiên, nút Quét mã QR và Nhập địa chỉ">
  <img src="docs/iphone.png" width="220" alt="Các máy trên iPhone, bản sáng: mỗi PC là một màn hình mang hình nền của nó">
  <img src="docs/iphone-toi.png" width="220" alt="Các máy trên iPhone, bản tối">
</p>

Giữ lâu một máy để quên nó. PC chỉ gửi ảnh hình nền (đã thu nhỏ) cho thiết bị đã đăng nhập.

## Chất lượng hình

Đổi độ phân giải, khung hình, bitrate, mã hoá và màn hình phát ở trang **Hình ảnh** trên PC, hoặc ngay trong lúc điều khiển trên iPhone, TV, trình duyệt và PC khác. Đổi là thấy ngay, không phải kết nối lại.

<p align="center">
  <img src="docs/pc-hinh-anh.png" width="640" alt="Trang Hình ảnh trên PC: độ phân giải, khung hình mỗi giây, bitrate, mã hoá, màn hình phát">
</p>
<p align="center">
  <img src="docs/iphone-dieu-khien.png" width="640" alt="App iPhone lúc điều khiển: bảng nổi bên trái có nút nhanh và chất lượng hình, nút keymap trên hình">
</p>

## Dùng ở ngoài

- Trên PC, trang **Thiết bị**, mục **Vào từ ngoài nhà**: bật **Từ Internet**. Router/modem phải chuyển cổng TCP 8443 về PC (PC tự mở cổng trên router có UPnP; modem nhà mạng thường phải làm tay một lần).
- Đặt **Tên miền riêng** (DDNS) để IP nhà đổi vẫn vào được. Tạo miễn phí ở [duckdns.org](https://www.duckdns.org), điền tên + token, PC tự cập nhật. Modem đã có DDNS thì chỉ cần điền tên.
- Ở xa và chưa ghép bằng mã QR: trên iPhone bấm **+** > **Thêm PC bằng địa chỉ** (trên TV chọn **Thêm PC**), nhập tên miền và tài khoản của PC.
- Chưa mở khoá Windows từ xa được: PC đang khoá màn hình, hoặc đang hỏi quyền quản trị (UAC), thì Windows không cho app chụp màn hình. Máy xem nói rõ lý do và hình tự hiện lại khi có người mở khoá hay trả lời ngay trên PC.

## Trên TV (Android TV / Google TV)

1. Chép `RemoteDesk-AndroidTV-*.apk` vào USB, cắm vào TV và cài bằng trình quản lý tệp (cho phép cài app ngoài cửa hàng).
2. Mở Remote Desk trên TV: PC trong cùng mạng tự hiện ra. Lần đầu đăng nhập bằng tài khoản của PC, lần sau vào thẳng.
3. Cắm chuột, bàn phím (USB hoặc Bluetooth) vào TV để điều khiển PC. Nút Quay lại của remote mở menu: game trên PC, chất lượng hình, tiếng, xoay hình, ngắt kết nối.
4. Tay cầm (USB hoặc Bluetooth): app tự nhận, trên PC thành tay cầm Xbox. PC cần driver [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases). Vào PC là mở màn chọn game (game Steam, Epic, Steam Big Picture); Select + Start để mở lại.

<p align="center">
  <img src="docs/tv-menu.png" width="700" alt="Menu trên TV trong lúc điều khiển: hàng game trên PC, dưới là chất lượng hình và ngắt kết nối">
</p>

5. TV làm màn hình thứ 2 của PC: cài một driver màn hình ảo có chữ ký (ví dụ Virtual Display Driver) để Windows có thêm màn hình, rồi bật "TV làm màn hình thứ 2" trên TV hoặc chọn "Màn hình phát: Thứ 2" trên PC.

## Điều khiển PC từ máy tính khác

**Bằng app Remote Desk** (cài trên cả hai PC): PC cùng mạng tự hiện ở mục **Máy khác** của trang **Máy tính**. Bấm vào nó, đăng nhập bằng tài khoản của PC kia, lần sau vào thẳng. PC ở xa thì bấm **Thêm bằng địa chỉ** rồi nhập tên miền hoặc địa chỉ Tailscale.

<p align="center">
  <img src="docs/pc-dieu-khien-pc.png" width="700" alt="Cửa sổ điều khiển PC khác: thanh công cụ có Xoay, Toàn màn hình, Chuột game, tiếng, Chất lượng">
</p>

- **Xoay** hình 0/90/180/270 độ (nhớ theo từng PC), **Toàn màn hình**, **Chuột game** (giữ chuột trong hình, cho game góc nhìn thứ nhất), tiếng, **Chất lượng** (độ phân giải, khung hình, bitrate, màn hình nào của PC kia). Đóng cửa sổ là ngắt.
- Phím tắt: giữ Ctrl + Alt + Shift rồi bấm R (xoay), F (toàn màn hình), M (chuột game), Q (ngắt). Cửa sổ đang ở trước mặt thì Win và Alt + Tab cũng gửi sang PC kia.
- Nghe được tiếng của PC kia. Chép chữ ở máy này thì dán được ở máy kia và ngược lại (tắt được trong **Chất lượng**).
- Tay cầm cắm vào máy này chơi được game trên PC kia (PC kia cần driver [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases)).

**Bằng trình duyệt** (không cần cài gì): mở Edge hoặc Chrome, vào `https://<IP PC>:8443`, cho qua cảnh báo chứng chỉ và đăng nhập. Bấm vào hình để chuột và bàn phím điều khiển PC kia (cả Win, Alt+Tab khi toàn màn hình); giữ Esc để thả chuột. Thanh công cụ cũng có **Xoay** và **Chất lượng**.

## Mạng và bảo mật

- Kênh điều khiển dùng TLS 1.3 (TLS 1.2 cho máy cũ), chứng chỉ PC được ghim trên iPhone và TV.
- App iPhone và cửa sổ điều khiển PC khác nhận hình qua UDP mã hoá AES-256-GCM từng gói, kèm 20% gói dư Reed-Solomon: mạng rớt vài gói vẫn không giật. UDP bị chặn thì tự dùng TCP. Ở ngoài, modem phải chuyển cả TCP và UDP 8443.
- Tailscale: cài Tailscale trên PC và iPhone (cùng tài khoản) là vào được từ mọi nơi mà không cần mở cổng. App thử mọi địa chỉ của PC cùng lúc và dùng đường thông đầu tiên.

## Chuyển file

- iPhone → PC: trong lúc điều khiển, mở bảng bằng nút nhỏ giữa mép trên, chọn **Gửi ảnh** hoặc **Gửi tệp**. File nằm trong thư mục **Tải về\Remote Desk** của PC.
- PC → iPhone: trang **Chuyển file** > **Chọn file…**, hoặc kéo file thả vào cửa sổ. iPhone tự tải về app **Tệp > Trên iPhone > Remote Desk > Nhận từ PC**, có nút Chia sẻ để lưu vào Ảnh.
- PC → PC: kéo file thả vào cửa sổ đang điều khiển PC kia. File PC kia gửi sang thì tự tải về **Tải về\Remote Desk**.

## Điều khiển iPhone có TrollVNC

Cho iPhone/iPad đã jailbreak và cài [TrollVNC](https://github.com/owngoal-dev/TrollVNC), cùng mạng Wi‑Fi. Nên đặt mật khẩu VNC trong Cài đặt > TrollVNC.

- Trên PC: trang **Khác**, mục **Điều khiển iPhone đã jailbreak** > **Điều khiển** (PC tự tìm iPhone qua Bonjour). Chuột trái là chạm, chuột phải là nút Home, chuột giữa là nút nguồn, cuộn chuột là vuốt, Ctrl + phím thành Command + phím.
- Trên một iPhone khác: mục **iPhone khác**, hoặc **+** > **Thêm iPhone (TrollVNC)**. Nút Home, bàn phím và nút nguồn ở nút nhỏ giữa mép trên.

## Cập nhật

- PC (bản cài bằng bộ cài): tự kiểm tra bản mới mỗi 6 giờ, tự tải và cài khi PC không bị điều khiển và cũng không đang điều khiển máy khác, rồi tự mở lại ở dạng thu nhỏ. Muốn chỉ báo mà không tự cài: thêm `[app]` `autoupdate=0` vào `remote_settings.ini`.
- TV: app hỏi GitHub khi mở, có bản mới thì ô **Cập nhật** hiện trong hàng máy.
- iPhone: app báo khi có bản mới. Cài bằng AltStore hoặc SideStore thì thêm nguồn `https://github.com/ductruongvu23/remote-desk/releases/latest/download/altstore.json` một lần (hoặc bấm **Thêm nguồn** trong app), các bản sau tự cập nhật.

## Tự build

- PC (MSYS2 UCRT64, `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-nsis mingw-w64-ucrt-x86_64-zlib`): `VERSION=1.2.3 bash build_host.sh` (bỏ `VERSION` thì là bản dev, không tự cập nhật), kiểm tra bằng `remote_host.exe --self-test`; bộ cài: `makensis -DVERSION=1.2.3 installer.nsi`.
- Thử tự động (cần Chrome hoặc Edge, `pip install aiohttp av cryptography numpy pillow`): `python tests/web_client_test.py` và `python tests/pc_view_test.py`. App TV: `python tests/tv_test.py <apk> <thư mục ảnh>` với máy ảo Android TV đang mở (bài thử xoá dữ liệu của app trên máy đó). App iPhone (Mac): `bash ios/build.sh --test` rồi `python tests/ios_test.py ios/build/shots`.
- iPhone (Mac có Xcode 26+): `bash ios/build.sh` ra IPA chưa ký; `bash ios/build.sh --test` chạy self-test trên Simulator và chụp ảnh giao diện vào `ios/build/shots`. Hoặc mở `ios/RemoteDesk.xcodeproj`, chọn Team rồi Run.
- Phát hành: `git tag v1.2.3 && git push origin v1.2.3`. GitHub Actions build bản PC, iPhone, TV và tạo Release.
