// remote_host.cpp: remote desktop kiểu Moonlight/Sunshine cho Windows, C++ thuần Win32, không thư viện ngoài.
//   Chụp: DXGI Desktop Duplication (màn hình chính) -> NV12 -> Media Foundation H.264 (NVENC/QSV, thiếu thì CPU)
//   Mạng: HTTPS + WebSocket qua Schannel, quảng bá mDNS _remotedesk._tcp. Điều khiển: SendInput. Đăng nhập bằng tài khoản do PC quản lý.
//   Giao diện: mỗi máy là một màn hình mang hình nền của nó, sáng/tối theo Windows.
//   Client: app iPhone (ios/), Android TV (android/), trình duyệt mở https://<IP PC>:8443 (remote_desktop.html), và chính app này
//   trên máy khác (trang Máy tính: giải mã và xoay bằng GPU). Keymap lưu ở remote_keymap.json.
//
// Build: bash build_host.sh       Chạy: remote_host.exe [--port 8443] [--theme light|dark] [--data thư_mục] | --self-test
// Thử:   remote_host.exe --self-test; python tests/pc_view_test.py; python tests/web_client_test.py
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>  // ID3D10Multithread
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <bcrypt.h>
#define SCHANNEL_USE_BLACKLISTS  // SCH_CREDENTIALS (TLS 1.3) chỉ khai báo khi có cờ này
#include <subauth.h>
#include <schannel.h>
#include <security.h>
#include <windns.h>
#include <commctrl.h>
#include <winioctl.h>
#include <setupapi.h>
#include <iphlpapi.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <gdiplus.h>
#include <winhttp.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <xinput.h>
#include <zlib.h>  // thư viện tĩnh của MSYS2 (libz.a), không cần DLL đi kèm
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <process.h>
#include <utility>
#include <condition_variable>
#include <vector>

// mingw thiếu uuid này cho ComPtr::As
__CRT_UUID_DECL(ICodecAPI, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda)
using Microsoft::WRL::ComPtr;
using std::string;
using Clock = std::chrono::steady_clock;

static std::atomic<int> g_fps{60}, g_mbps{20}, g_width{1920};
static const int RES_W[] = {1280, 1920, 2560, 0}, FPS_V[] = {30, 60, 90, 120}, RATE_V[] = {5, 10, 20, 30, 50};  // 0 = độ phân giải gốc
// Giá trị bất kỳ trong khoảng này (iPhone chỉnh bằng thanh trượt); các mức trên chỉ là nút chọn nhanh trên cửa sổ PC
static bool quality_ok(int grp, int v) {
    return grp == 0 ? v == 0 || (v >= 640 && v <= 3840) : grp == 1 ? v >= 10 && v <= 144 : grp == 2 ? v >= 1 && v <= 150 : true;
}
static int g_port = 8443;
static std::atomic<bool> g_hevc{true}, g_remote{false};
static bool g_arrow = false;                 // cửa sổ điều khiển PC khác: hiện cả con trỏ của máy này
static std::atomic<bool> g_sound{true};  // điều khiển PC khác: phát tiếng của PC đó ra loa máy này
static std::atomic<int> g_disp{0};  // màn hình phát: 0 chính, 1 màn hình thứ hai...  // mã hoá HEVC; cho vào từ Internet (mở cổng router)
static std::wstring g_dir;  // thư mục chứa exe
static CredHandle g_cred, g_ccred;  // TLS: phía máy chủ; phía nối tới PC khác
static PCCERT_CONTEXT g_cert;
static HWND g_hwnd;  // cửa sổ chính (null khi self-test)
// --test (bộ thử tự động): chỉ nghe 127.0.0.1, không quảng bá, không dò mạng, cửa sổ nằm ngoài màn hình và không giành focus.
static bool g_test;
static bool g_min;  // --show=min: mở thu nhỏ, không giành focus
static std::mutex g_logmu;
static std::vector<string> g_logq;
#define WM_APP_LOG (WM_APP + 1)
#define WM_APP_SET (WM_APP + 2)  // iPhone đổi chất lượng: wParam nhóm (0 độ phân giải, 1 fps, 2 bitrate, 3 mã hoá), lParam giá trị

static void logf(const char* fmt, ...) {
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    printf("%s\n", b);
    fflush(stdout);
    std::lock_guard g(g_logmu);
    g_logq.push_back(b);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_LOG, 0, 0);
}

// Chạy f(a...) ở luồng riêng, không chờ. std::thread(...).detach() của winpthreads để rò một tay cầm mỗi luồng, mà app chạy hàng tuần và
// mỗi lần thiết bị dò máy là một luồng. false: Windows không mở thêm luồng được.
template <class F, class... A> static bool go(F f, A... a) {
    auto* p = new auto([f = std::move(f), ... a = std::move(a)]() mutable { f(std::move(a)...); });
    using Job = std::remove_pointer_t<decltype(p)>;
    HANDLE h = (HANDLE)_beginthreadex(nullptr, 0, [](void* q) -> unsigned { return (*std::unique_ptr<Job>((Job*)q))(), 0; }, p, 0, nullptr);
    if (!h) return delete p, false;
    return CloseHandle(h), true;
}

static string read_file(const std::wstring& p) {
    std::ifstream f(std::filesystem::path(p), std::ios::binary);
    return f ? string(std::istreambuf_iterator<char>(f), {}) : string();
}
static string utf8(const std::wstring& w) {
    string s(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), (int)s.size(), nullptr, nullptr);
    s.pop_back();
    return s;
}

static string pc_name() {
    if (g_test) return "MAY-CHINH";  // chạy thử: tên và địa chỉ mẫu, ảnh chụp không lộ máy và mạng thật
    wchar_t c[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = ARRAYSIZE(c);
    return GetComputerNameW(c, &n) ? utf8(c) : "PC";
}

// ======================= H.264 / HEVC Annex B =======================
static std::vector<std::pair<size_t, size_t>> nal_spans(const string& d) {  // (đầu payload, cuối)
    std::vector<size_t> st;
    for (size_t i = 0; i + 2 < d.size(); i++)
        if (!d[i] && !d[i + 1] && d[i + 2] == 1) st.push_back(i + 3), i += 2;
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t k = 0; k < st.size(); k++) {
        size_t e = k + 1 < st.size() ? st[k + 1] - 3 : d.size();
        while (e > st[k] && !d[e - 1]) e--;
        if (e > st[k]) out.push_back({st[k], e});
    }
    return out;
}
static int nal_type(const string& d, size_t s, bool hevc) { return hevc ? ((uint8_t)d[s] >> 1) & 63 : (uint8_t)d[s] & 31; }
static bool has_nal(const string& d, int t, bool hevc = false) {
    for (auto [s, e] : nal_spans(d)) if (nal_type(d, s, hevc) == t) return true;
    return false;
}
// Khung khoá: IDR (5) của H.264; IRAP (16–21: BLA, IDR, CRA) của HEVC.
static bool is_key(const string& d, bool hevc = false) {
    for (auto [s, e] : nal_spans(d)) {
        int t = nal_type(d, s, hevc);
        if (hevc ? (t >= 16 && t <= 21) : t == 5) return true;
    }
    return false;
}
// Ghi nhớ bộ tham số (H.264: SPS 7 + PPS 8; HEVC: VPS 32 + SPS 33 + PPS 34), gắn lại vào khung khoá nếu encoder không lặp.
static bool fix_headers(string& d, string& hdrs, bool hevc = false) {
    bool key = is_key(d, hevc);
    if (has_nal(d, hevc ? 33 : 7, hevc)) {
        hdrs.clear();
        for (auto [s, e] : nal_spans(d)) {
            int t = nal_type(d, s, hevc);
            if (hevc ? (t >= 32 && t <= 34) : (t == 7 || t == 8)) hdrs += string("\0\0\0\1", 4) + d.substr(s, e - s);
        }
    } else if (key && !hdrs.empty()) d = hdrs + d;
    return key;
}

// ======================= Chụp màn hình (DXGI) =======================
// Màn hình đặt dọc hoặc lật ngược trong Windows: DXGI vẫn trả hình chưa xoay, phải xoay rot*90 độ theo chiều kim đồng hồ
// thì hình mới đứng thẳng và khớp toạ độ chuột. Đi theo khối 32×32 để không trượt cache.
static void rotate_bgra(const uint8_t* src, size_t pitch, int w, int h, int rot, uint8_t* dst) {
    int dw = rot & 1 ? h : w;
    for (int by = 0; by < h; by += 32)
        for (int bx = 0; bx < w; bx += 32)
            for (int y = by; y < std::min(h, by + 32); y++)
                for (int x = bx; x < std::min(w, bx + 32); x++) {
                    int X = rot == 1 ? h - 1 - y : rot == 2 ? w - 1 - x : y, Y = rot == 1 ? x : rot == 2 ? h - 1 - y : w - 1 - x;
                    memcpy(dst + ((size_t)Y * dw + X) * 4, src + y * pitch + x * 4, 4);
                }
}
struct Capture {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> staging;
    int w = 0, h = 0;           // cỡ hình như người dùng nhìn thấy (đã xoay)
    int tw = 0, th = 0, rot = 0;  // cỡ hình DXGI trả về và số lần 90 độ phải xoay
    int idx = 0, outs = 0;      // đang chụp màn hình thứ mấy trên tổng số
    HRESULT err = S_OK;         // lần init hỏng gần nhất vì sao
    std::vector<uint8_t> bgra;  // khung gần nhất, stride w*4
    std::vector<uint8_t> shape, saved;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
    POINT pos{};
    bool visible = false;
    int px0 = 0, py0 = 0, px1 = 0, py1 = 0;  // vùng đã vẽ con trỏ

    RECT desk{};  // vị trí màn hình đang chụp trên desktop ảo (màn hình phụ có toạ độ khác 0)
    wchar_t name[32]{};  // \\.\DISPLAYn, để đổi chế độ màn hình

    // disp: 0 = màn hình chính, 1, 2... = các màn hình khác xếp từ trái sang phải (màn hình ảo cho TV cũng tính).
    // Không có màn hình đó thì chụp màn hình chính.
    bool init(int disp = 0) {
        dup.Reset(); staging.Reset(); ctx.Reset(); dev.Reset();
        bgra.clear(), py1 = py0 = 0;  // đổi độ phân giải: khung cũ sai cỡ, chưa có khung mới thì không đổi màu/vẽ chuột
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        std::vector<std::pair<ComPtr<IDXGIAdapter1>, ComPtr<IDXGIOutput>>> all;
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; j++) all.push_back({a, o});
        }
        auto rect = [](auto& p) { DXGI_OUTPUT_DESC d; p.second->GetDesc(&d); return d.DesktopCoordinates; };
        std::stable_sort(all.begin(), all.end(), [&](auto& x, auto& y) {
            RECT a = rect(x), b = rect(y);
            bool pa = !a.left && !a.top, pb = !b.left && !b.top;
            return pa != pb ? pa : a.left < b.left;
        });
        outs = (int)all.size(), idx = disp >= 0 && disp < outs ? disp : 0;
        if (all.empty()) return false;
        auto& [ad, out] = all[idx];
        ComPtr<IDXGIOutput1> o1;
        if (FAILED(err = out.As(&o1)) ||
            FAILED(err = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) ||
            FAILED(err = o1->DuplicateOutput(dev.Get(), &dup)))
            return false;
        DXGI_OUTPUT_DESC od;
        out->GetDesc(&od);
        desk = od.DesktopCoordinates;
        wcscpy_s(name, od.DeviceName);
        w = desk.right - desk.left, h = desk.bottom - desk.top;
        DXGI_OUTDUPL_DESC dd;
        dup->GetDesc(&dd);
        rot = std::max(0, (int)dd.Rotation - (int)DXGI_MODE_ROTATION_IDENTITY);
        return true;
    }
    // 1 = có thay đổi (hình hoặc chuột), 0 = hết giờ, -1 = mất quyền (cần init lại)
    int grab(UINT timeout_ms) {
        DXGI_OUTDUPL_FRAME_INFO fi;
        ComPtr<IDXGIResource> res;
        if (!dup) return -1;  // init chưa được
        HRESULT hr = dup->AcquireNextFrame(timeout_ms, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
        if (FAILED(hr)) return -1;
        if (fi.LastMouseUpdateTime.QuadPart) visible = fi.PointerPosition.Visible, pos = fi.PointerPosition.Position;
        if (fi.PointerShapeBufferSize) {
            shape.resize(fi.PointerShapeBufferSize);
            UINT req;
            if (FAILED(dup->GetFramePointerShape((UINT)shape.size(), shape.data(), &req, &si))) shape.clear();
        }
        if (fi.LastPresentTime.QuadPart) {
            ComPtr<ID3D11Texture2D> tex;
            res.As(&tex);
            D3D11_TEXTURE2D_DESC td;
            tex->GetDesc(&td);
            if (!staging || (int)td.Width != tw || (int)td.Height != th) {
                tw = td.Width, th = td.Height;
                w = rot & 1 ? th : tw, h = rot & 1 ? tw : th;
                td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                td.MiscFlags = 0, td.MipLevels = td.ArraySize = 1;
                staging.Reset();
                dev->CreateTexture2D(&td, nullptr, &staging);
            }
            ctx->CopyResource(staging.Get(), tex.Get());
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                bgra.resize((size_t)w * h * 4);
                if (rot) rotate_bgra((uint8_t*)m.pData, m.RowPitch, tw, th, rot, bgra.data());
                else for (int y = 0; y < h; y++) memcpy(&bgra[(size_t)y * w * 4], (uint8_t*)m.pData + (size_t)y * m.RowPitch, w * 4);
                ctx->Unmap(staging.Get(), 0);
            }
        }
        dup->ReleaseFrame();
        return 1;
    }
    // Desktop Duplication không có con trỏ trong hình: vẽ vào, đổi màu xong thì khôi phục.
    void cursor(bool draw) {
        if (!draw) {
            for (int y = py0, i = 0; y < py1; y++, i++)
                memcpy(&bgra[((size_t)y * w + px0) * 4], &saved[(size_t)i * (px1 - px0) * 4], (px1 - px0) * 4);
            py1 = py0;
            return;
        }
        if (!visible || shape.empty() || bgra.empty()) return;
        bool mono = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        int cw = si.Width, ch = mono ? si.Height / 2 : si.Height;
        px0 = std::max(0, (int)pos.x), py0 = std::max(0, (int)pos.y);
        px1 = std::min(w, (int)pos.x + cw), py1 = std::min(h, (int)pos.y + ch);
        if (px0 >= px1 || py0 >= py1) { py1 = py0; return; }
        saved.resize((size_t)(px1 - px0) * (py1 - py0) * 4);
        for (int y = py0, i = 0; y < py1; y++, i++)
            memcpy(&saved[(size_t)i * (px1 - px0) * 4], &bgra[((size_t)y * w + px0) * 4], (px1 - px0) * 4);
        for (int y = py0; y < py1; y++)
            for (int x = px0; x < px1; x++) {
                int sx = x - pos.x, sy = y - pos.y;
                uint8_t* d = &bgra[((size_t)y * w + x) * 4];
                if (mono) {
                    int bit = 0x80 >> (sx & 7);
                    bool a = shape[sy * si.Pitch + sx / 8] & bit, xr = shape[(sy + ch) * si.Pitch + sx / 8] & bit;
                    for (int c = 0; c < 3; c++) d[c] = a ? (xr ? 255 - d[c] : d[c]) : (xr ? 255 : 0);
                } else {
                    const uint8_t* s = &shape[sy * si.Pitch + sx * 4];
                    for (int c = 0; c < 3; c++)
                        d[c] = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ? (s[c] * s[3] + d[c] * (255 - s[3])) / 255
                               : s[3] ? d[c] ^ s[c] : s[c];
                }
            }
    }
};

// BGRA (sw×sh) -> NV12 (dw×dh), hệ số BT.709 giới hạn (trình duyệt mặc định 709 cho HD). Thu nhỏ thì nội suy song tuyến:
// lấy mẫu gần nhất làm chữ răng cưa, nhoè khi PC nét hơn TV.
// shortcut: đổi màu trên CPU (~3 ms ở 1080p); muốn 4K/120 thì chuyển sang Video Processor trên GPU.
// Chia hàng cho các nhân CPU (1080p một nhân mất ~9 ms, là một nửa thời gian của cả khung). Mỗi phần bắt đầu ở hàng
// chẵn vì hàng UV đi theo hàng chẵn, nên các phần không ghi đè nhau.
static void bgra_to_nv12(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
    bool same = sw == dw && sh == dh;
    // vị trí nguồn của tâm điểm đích, 8 bit phần lẻ; điểm trái/trên kẹp để còn điểm bên phải/dưới
    auto map = [](int i, int s, int d, int& at, int& f) {
        int64_t p = std::max<int64_t>(0, (int64_t)(2 * i + 1) * s * 128 / d - 128);
        at = std::min((int)(p >> 8), std::max(0, s - 2)), f = at == (int)(p >> 8) ? (int)(p & 255) : 255;
        if (s < 2) at = 0, f = 0;
    };
    std::vector<int> sxs(dw), fxs(dw);
    for (int x = 0; x < dw; x++) {
        if (same) sxs[x] = x * 4, fxs[x] = 0;
        else map(x, sw, dw, sxs[x], fxs[x]), sxs[x] *= 4;
    }
    uint8_t* uv = dst + (size_t)dw * dh;
    auto rows = [&](int y0, int y1) {
    for (int y = y0; y < y1; y++) {
        int sy = y, fy = 0;
        if (!same) map(y, sh, dh, sy, fy);
        const uint8_t* r0 = src + (size_t)sy * sw * 4;
        const uint8_t* r1 = fy ? r0 + (size_t)sw * 4 : r0;
        auto rgb = [&](int x, int c[3]) {
            const uint8_t *a = r0 + sxs[x], *b = r1 + sxs[x];
            int fx = fxs[x];
            if (!fx && !fy) { c[0] = a[0], c[1] = a[1], c[2] = a[2]; return; }
            for (int k = 0; k < 3; k++) {
                int t = a[k] * (256 - fx) + a[k + 4] * fx, u = b[k] * (256 - fx) + b[k + 4] * fx;
                c[k] = (t * (256 - fy) + u * fy + 32768) >> 16;
            }
        };
        uint8_t* yd = dst + (size_t)y * dw;
        int p[3];
        for (int x = 0; x < dw; x++) {
            rgb(x, p);
            yd[x] = (uint8_t)(((47 * p[2] + 157 * p[1] + 16 * p[0] + 128) >> 8) + 16);
        }
        if (y & 1) continue;
        uint8_t* ud = uv + (size_t)(y / 2) * dw;
        for (int x = 0; x < dw; x += 2) {
            rgb(x, p);
            ud[x] = (uint8_t)(((-26 * p[2] - 86 * p[1] + 112 * p[0] + 128) >> 8) + 128);
            ud[x + 1] = (uint8_t)(((112 * p[2] - 102 * p[1] - 10 * p[0] + 128) >> 8) + 128);
        }
    }
    };
    int n = dh < 64 ? 1 : (int)std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    int step = ((dh + n - 1) / n + 1) & ~1;
    std::vector<std::thread> th;
    for (int y0 = step; y0 < dh; y0 += step) th.emplace_back(rows, y0, std::min(dh, y0 + step));
    rows(0, std::min(dh, step));
    for (auto& t : th) t.join();
}

// Khung phát vừa màn hình client (fw×fh, 0 = không biết): giữ tỉ lệ, không phóng to, cạnh chẵn cho encoder.
// most: cạnh dài nhất card đồ hoạ mã hoá được. Màn siêu rộng 5120 mà đòi H.264 thì NVENC từ chối, rơi về mã hoá bằng CPU, rất chậm.
static void fit_size(int sw, int sh, int width, int fw, int fh, int& dw, int& dh, int most = 8192) {
    dw = std::min(width ? width : sw, sw), dh = (int)((int64_t)sh * dw / sw);
    if (fw <= 0 || fh <= 0) fw = fh = most;
    fw = std::min(fw, most), fh = std::min(fh, most);
    if (dw > fw || dh > fh) {
        double s = std::min((double)fw / dw, (double)fh / dh);
        dw = (int)(dw * s), dh = (int)(dh * s);
    }
    dw &= ~1, dh &= ~1;
}

// Chế độ màn hình PC khớp TV (TV bật "Khớp độ phân giải TV"): đúng fw×fh nếu có, không thì chế độ lớn nhất cùng tỉ lệ
// và không lớn hơn TV; tần số gần tần số đang dùng nhất. -1 = không có chế độ hợp.
struct Mode { int w, h, hz; };
static int pick_mode(const std::vector<Mode>& ms, int cur_hz, int fw, int fh) {
    int best = -1;
    auto better = [&](const Mode& a, const Mode& b) {
        if ((int64_t)a.w * a.h != (int64_t)b.w * b.h) return (int64_t)a.w * a.h > (int64_t)b.w * b.h;
        return std::abs(a.hz - cur_hz) < std::abs(b.hz - cur_hz);
    };
    for (int i = 0; i < (int)ms.size(); i++) {
        auto& m = ms[i];
        if (m.w > fw || m.h > fh || (int64_t)m.w * fh != (int64_t)m.h * fw) continue;
        if (best < 0 || better(m, ms[best])) best = i;
    }
    return best;
}
// Đổi tạm (CDS_FULLSCREEN: không ghi registry, khởi động lại là về như cũ); trả "WxH@Hz" hoặc rỗng nếu không đổi được.
static string set_mode(const wchar_t* dev, int fw, int fh) {
    DEVMODEW cur{}, dm{};
    cur.dmSize = dm.dmSize = sizeof dm;
    if (!EnumDisplaySettingsW(dev, ENUM_CURRENT_SETTINGS, &cur)) return "";
    std::vector<Mode> ms;
    std::vector<DEVMODEW> all;
    for (DWORD i = 0; EnumDisplaySettingsW(dev, i, &dm); i++)
        if (dm.dmBitsPerPel == 32) ms.push_back({(int)dm.dmPelsWidth, (int)dm.dmPelsHeight, (int)dm.dmDisplayFrequency}), all.push_back(dm);
    int i = pick_mode(ms, (int)cur.dmDisplayFrequency, fw, fh);
    if (i < 0) return "";
    if (ms[i].w == (int)cur.dmPelsWidth && ms[i].h == (int)cur.dmPelsHeight) return "";
    DEVMODEW m = all[i];
    m.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    if (ChangeDisplaySettingsExW(dev, &m, nullptr, CDS_FULLSCREEN, nullptr) != DISP_CHANGE_SUCCESSFUL) return "";
    return std::to_string(ms[i].w) + "x" + std::to_string(ms[i].h) + "@" + std::to_string(ms[i].hz);
}

// ======================= Mã hoá HEVC / H.264 (Media Foundation) =======================
struct Encoder {
    ComPtr<IMFTransform> mft;
    ComPtr<IMFMediaEventGenerator> gen;
    ComPtr<ICodecAPI> api;
    DWORD in_id = 0, out_id = 0, out_cb = 0;
    bool async = false, provides = false, hevc = false;  // HEVC: cùng chất lượng tốn khoảng nửa bitrate so với H.264
    int w = 0, h = 0, fps = 0, need_input = 0, pending = 0;  // pending: khung đã đưa vào, chưa lấy gói ra
    string name, hdrs;

    bool setv(const GUID& g, UINT v, VARTYPE vt = VT_UI4) {
        VARIANT var;
        VariantInit(&var);
        var.vt = vt;
        if (vt == VT_BOOL) var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; else var.ulVal = v;
        return api && SUCCEEDED(api->SetValue(&g, &var));
    }
    bool setup(IMFActivate* act, int mbps) {
        if (FAILED(act->ActivateObject(IID_PPV_ARGS(&mft)))) return false;
        WCHAR* fn = nullptr;
        UINT32 len;
        if (SUCCEEDED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fn, &len))) name = utf8(fn), CoTaskMemFree(fn);
        ComPtr<IMFAttributes> at;
        UINT32 as = 0;
        if (SUCCEEDED(mft->GetAttributes(&at))) {
            at->GetUINT32(MF_TRANSFORM_ASYNC, &as);
            if (as) at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            at->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        async = as;
        if (async && FAILED(mft.As(&gen))) return false;
        if (mft->GetStreamIDs(1, &in_id, 1, &out_id) == E_NOTIMPL) in_id = out_id = 0;
        mft.As(&api);
        setv(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        setv(CODECAPI_AVEncCommonMeanBitRate, mbps * 1000000);
        setv(CODECAPI_AVLowLatencyMode, 1, VT_BOOL);
        setv(CODECAPI_AVEncMPVGOPSize, fps * 10);
        setv(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        ComPtr<IMFMediaType> ot, it;
        MFCreateMediaType(&ot);
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        ot->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        ot->SetUINT32(MF_MT_AVG_BITRATE, mbps * 1000000);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_Main);
        ot->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(mft->SetOutputType(out_id, ot.Get(), 0))) return false;
        MFCreateMediaType(&it);
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, fps, 1);
        if (FAILED(mft->SetInputType(in_id, it.Get(), 0))) return false;
        stream_info();
        ComPtr<IMFMediaType> cur;  // một số encoder chỉ để SPS/PPS ở đây
        UINT32 n = 0;
        if (SUCCEEDED(mft->GetOutputCurrentType(out_id, &cur)) && SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) && n) {
            hdrs.resize(n);
            cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, (UINT8*)hdrs.data(), n, nullptr);
        }
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }
    void stream_info() {
        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(out_id, &osi);
        provides = osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
        out_cb = std::max<DWORD>(osi.cbSize, w * h * 3 / 2);
    }
    // only: 1 = chỉ phần cứng, 2 = chỉ phần mềm, 0 = phần cứng rồi phần mềm
    bool init(int w_, int h_, int fps_, int mbps, int only = 0, bool hevc_ = false) {
        w = w_, h = h_, fps = fps_, hevc = hevc_;
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, out{MFMediaType_Video, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
        for (UINT32 flags : {MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER}) {
            if ((only == 1 && !(flags & MFT_ENUM_FLAG_HARDWARE)) || (only == 2 && (flags & MFT_ENUM_FLAG_HARDWARE))) continue;
            IMFActivate** acts = nullptr;
            UINT32 n = 0;
            if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, &acts, &n))) continue;
            bool ok = false;
            for (UINT32 i = 0; i < n; i++) {
                if (!ok && setup(acts[i], mbps)) {
                    // thử một khung để loại encoder nhận kiểu nhưng không chạy (vd. thiếu D3D)
                    std::vector<uint8_t> blank((size_t)w * h * 3 / 2, 128);
                    std::vector<string> o;
                    ok = encode(blank.data(), 0, true, o);
                    drain(o, 200);  // gói của khung thử bỏ đi tại đây, không để lẫn vào lượt phát đầu
                }
                if (!ok) { if (mft) acts[i]->ShutdownObject(); mft.Reset(), gen.Reset(), api.Reset(), need_input = 0, pending = 0, hdrs.clear(); }
                acts[i]->Release();
            }
            CoTaskMemFree(acts);
            if (ok) return true;
        }
        return false;
    }
    bool pull(std::vector<string>& out) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.dwStreamID = out_id;
        ComPtr<IMFSample> own;
        if (!provides) {
            ComPtr<IMFMediaBuffer> b;
            MFCreateSample(&own);
            MFCreateMemoryBuffer(out_cb, &b);
            own->AddBuffer(b.Get());
            ob.pSample = own.Get();
        }
        DWORD st = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &ob, &st);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> t;
            if (SUCCEEDED(mft->GetOutputAvailableType(out_id, 0, &t))) mft->SetOutputType(out_id, t.Get(), 0);
            stream_info();
            return true;
        }
        if (FAILED(hr) || !ob.pSample) return false;
        ComPtr<IMFMediaBuffer> cb;
        BYTE* p;
        DWORD n;
        if (SUCCEEDED(ob.pSample->ConvertToContiguousBuffer(&cb)) && SUCCEEDED(cb->Lock(&p, nullptr, &n))) {
            out.emplace_back((char*)p, n);
            fix_headers(out.back(), hdrs, hevc);
            cb->Unlock();
        }
        if (provides) ob.pSample->Release();
        return true;
    }
    bool event(MediaEventType& t, bool wait) {
        ComPtr<IMFMediaEvent> ev;
        if (FAILED(gen->GetEvent(wait ? 0 : MF_EVENT_FLAG_NO_WAIT, &ev))) return false;
        return SUCCEEDED(ev->GetType(&t));
    }
    bool encode(const uint8_t* nv12, int64_t idx, bool key, std::vector<string>& out) {
        if (key) setv(CODECAPI_AVEncVideoForceKeyFrame, 1);
        ComPtr<IMFMediaBuffer> b;
        ComPtr<IMFSample> s;
        DWORD sz = w * h * 3 / 2;
        BYTE* p;
        if (FAILED(MFCreateMemoryBuffer(sz, &b)) || FAILED(b->Lock(&p, nullptr, nullptr))) return false;
        memcpy(p, nv12, sz);
        b->Unlock();
        b->SetCurrentLength(sz);
        MFCreateSample(&s);
        s->AddBuffer(b.Get());
        s->SetSampleTime(idx * 10000000LL / fps);
        s->SetSampleDuration(10000000LL / fps);
        if (!async) {
            if (FAILED(mft->ProcessInput(in_id, s.Get(), 0))) return false;
            while (pull(out)) {}
            return true;
        }
        MediaEventType t;
        while (!need_input) {  // encoder thường nhận khung mới ngay; gói xong trong lúc chờ thì lấy luôn
            if (!event(t, true)) return false;
            if (t == METransformNeedInput) need_input++;
            else if (t == METransformHaveOutput) pull(out), pending = std::max(0, pending - 1);
        }
        if (FAILED(mft->ProcessInput(in_id, s.Get(), 0))) return false;
        need_input--, pending++;
        // Không ngủ chờ gói của khung này (Sleep trên Windows có thể tới 15,6 ms, làm khung/s tụt còn ~30):
        // vòng phát gọi drain() mỗi lượt và chụp khung kế trong lúc NVENC đang mã hoá.
        drain(out);
        return true;
    }
    // Lấy các gói đã mã hoá xong; wait_ms > 0 thì chờ tới khi lấy hết hoặc hết giờ (dùng khi thử và khi kết thúc).
    void drain(std::vector<string>& out, int wait_ms = 0) {
        MediaEventType t;
        for (auto t0 = Clock::now(); async && pending > 0;) {
            if (!event(t, false)) {
                if (Clock::now() - t0 >= std::chrono::milliseconds(wait_ms)) break;
                Sleep(1);
                continue;
            }
            if (t == METransformNeedInput) need_input++;
            else if (t == METransformHaveOutput) pull(out), pending--;
        }
    }
};

// ======================= Giải mã và vẽ bằng GPU (cửa sổ Điều khiển PC khác) =======================
// Media Foundation giải mã ra texture D3D11, video processor đổi màu, co giãn và xoay thẳng ra cửa sổ, không qua CPU.
// Đo ở 1080p: ~0,5 ms mỗi khung, vào khung nào ra khung đó.
struct Player {
    std::mutex m;  // luồng mạng giải mã; luồng giao diện vẽ lại khi đổi cỡ cửa sổ hoặc xoay
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<IMFDXGIDeviceManager> mgr;
    ComPtr<IMFTransform> mft;
    ComPtr<IMFSample> last;  // khung mới nhất, giữ lại để vẽ lại
    ComPtr<ID3D11VideoProcessorEnumerator> vpe;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<IDXGISwapChain1> sc;
    HWND hwnd = nullptr;
    int w = 0, h = 0, vpw = 0, vph = 0, scw = 0, sch = 0, rot = 0;  // w, h: cỡ bề mặt giải mã; rot: số lần xoay 90 độ
    RECT crop{};                                                    // phần có hình (1080p được mã hoá thành 1088 hàng)
    bool hevc = false;

    static bool find(bool hevc, ComPtr<IMFTransform>* out = nullptr) {  // HEVC cần gói "HEVC Video Extensions", nhiều máy không có
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
        IMFActivate** a = nullptr;
        UINT32 n = 0;
        MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &a, &n);
        for (UINT32 i = 0; i < n; i++) {
            if (out && !*out) a[i]->ActivateObject(IID_PPV_ARGS(out->GetAddressOf()));
            a[i]->Release();
        }
        CoTaskMemFree(a);
        return n > 0;
    }
    bool open(HWND target) {
        std::lock_guard g(m);
        hwnd = target, last.Reset(), mft.Reset(), vp.Reset(), vpe.Reset(), sc.Reset();
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) ||
            FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx)))
            return false;
        ComPtr<ID3D10Multithread> mt;  // bộ giải mã dùng thiết bị này từ luồng của nó
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
        UINT tok = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&tok, &mgr)) || FAILED(mgr->ResetDevice(dev.Get(), tok))) return false;
        if (!hwnd) return true;
        ComPtr<IDXGIDevice1> dd;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> f;
        if (FAILED(dev.As(&dd)) || FAILED(dd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&f)))) return false;
        dd->SetMaximumFrameLatency(1);
        RECT r;
        GetClientRect(hwnd, &r);
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = scw = std::max<int>(1, r.right), d.Height = sch = std::max<int>(1, r.bottom);
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM, d.SampleDesc.Count = 1, d.BufferCount = 2;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, d.Scaling = DXGI_SCALING_STRETCH;
        if (FAILED(f->CreateSwapChainForHwnd(dev.Get(), hwnd, &d, nullptr, nullptr, &sc))) return false;
        f->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        return true;
    }
    bool start(bool hevc_) {  // mở bộ giải mã cho luồng mới (đổi H.264/HEVC thì mở lại)
        hevc = hevc_, mft.Reset(), last.Reset();
        if (!find(hevc, &mft) || !mft) return false;
        ComPtr<IMFAttributes> at;
        if (SUCCEEDED(mft->GetAttributes(&at))) at->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);  // ra khung ngay, không chờ khung sau
        if (FAILED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr.Get()))) return false;
        ComPtr<IMFMediaType> it;
        MFCreateMediaType(&it);
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, 1920, 1080);  // cỡ thật lấy từ SPS, báo qua STREAM_CHANGE
        if (FAILED(mft->SetInputType(0, it.Get(), 0)) || !out_type()) return false;
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }
    bool out_type() {
        ComPtr<IMFMediaType> t;
        for (DWORD i = 0; SUCCEEDED(mft->GetOutputAvailableType(0, i, &t)); i++) {
            GUID g{};
            t->GetGUID(MF_MT_SUBTYPE, &g);
            if (g != MFVideoFormat_NV12) continue;
            UINT32 tw = 0, th = 0;
            MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &tw, &th);
            w = (int)tw, h = (int)th, crop = {0, 0, w, h};
            vp.Reset();  // cỡ hình đổi: dựng lại bộ xử lý hình
            MFVideoArea a{};
            if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof a, nullptr)) && a.Area.cx && a.Area.cy)
                crop = {a.OffsetX.value, a.OffsetY.value, a.OffsetX.value + a.Area.cx, a.OffsetY.value + a.Area.cy};
            return SUCCEEDED(mft->SetOutputType(0, t.Get(), 0));
        }
        return false;
    }
    // Giải một khung Annex B và vẽ. false: bộ giải mã hỏng hoặc mất card đồ hoạ, phải mở lại từ khung khoá.
    bool feed(const char* p, size_t n, bool hevc_, int64_t t100ns) {
        std::lock_guard g(m);
        if ((!mft || hevc != hevc_) && !start(hevc_)) return false;
        ComPtr<IMFSample> s;
        ComPtr<IMFMediaBuffer> b;
        BYTE* d;
        if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer((DWORD)n, &b)) || FAILED(b->Lock(&d, nullptr, nullptr))) return false;
        memcpy(d, p, n);
        b->Unlock();
        b->SetCurrentLength((DWORD)n);
        s->AddBuffer(b.Get());
        s->SetSampleTime(t100ns);
        if (FAILED(mft->ProcessInput(0, s.Get(), 0))) return mft.Reset(), false;
        bool got = false;
        for (;;) {
            MFT_OUTPUT_DATA_BUFFER ob{};
            DWORD st = 0;
            HRESULT hr = mft->ProcessOutput(0, 1, &ob, &st);
            if (ob.pEvents) ob.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE && out_type()) continue;
            if (FAILED(hr)) {
                if (hr != MF_E_TRANSFORM_NEED_MORE_INPUT) return mft.Reset(), false;
                break;
            }
            last.Attach(ob.pSample);
            got = true;
        }
        return !got || present(false);
    }
    static RECT fit(int sw, int sh, int W, int H) {  // giữ tỉ lệ, viền đen
        double k = std::min((double)W / std::max(1, sw), (double)H / std::max(1, sh));
        int dw = std::max(1, (int)lround(sw * k)), dh = std::max(1, (int)lround(sh * k)), x = (W - dw) / 2, y = (H - dh) / 2;
        return {x, y, x + dw, y + dh};
    }
    RECT shown(int W, int H) const {  // chỗ hình nằm trong vùng W×H sau khi xoay
        int cw = crop.right - crop.left, ch = crop.bottom - crop.top;
        return rot & 1 ? fit(ch, cw, W, H) : fit(cw, ch, W, H);
    }
    bool draw(ID3D11Texture2D* dst, int W, int H) {
        ComPtr<IMFMediaBuffer> mb;
        ComPtr<IMFDXGIBuffer> db;
        ComPtr<ID3D11Texture2D> tex;
        UINT slice = 0;
        if (FAILED(last->GetBufferByIndex(0, &mb)) || FAILED(mb.As(&db)) || FAILED(db->GetResource(IID_PPV_ARGS(&tex)))) return false;
        db->GetSubresourceIndex(&slice);
        if (!vp || vpw != W || vph != H) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {60, 1}, (UINT)w, (UINT)h, {60, 1}, (UINT)W, (UINT)H,
                                                  D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
            vp.Reset(), vpe.Reset();
            if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpe)) || FAILED(vdev->CreateVideoProcessor(vpe.Get(), 0, &vp))) return false;
            vpw = W, vph = H;
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D, iv.Texture2D.ArraySlice = slice;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
        ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> in;
        ComPtr<ID3D11VideoProcessorOutputView> out;
        if (FAILED(vdev->CreateVideoProcessorInputView(tex.Get(), vpe.Get(), &iv, &in)) ||
            FAILED(vdev->CreateVideoProcessorOutputView(dst, vpe.Get(), &ov, &out)))
            return false;
        RECT to = shown(W, H), all{0, 0, W, H};
        D3D11_VIDEO_COLOR black{};
        black.RGBA.A = 1;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{}, rgb{};  // PC phát BT.709 giới hạn; cửa sổ là RGB đủ dải
        yuv.YCbCr_Matrix = 1, yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);  // không để driver tự "làm đẹp" màu
        vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &yuv);
        vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &rgb);
        vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), FALSE, &black);
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &crop);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &to);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &all);
        vctx->VideoProcessorSetStreamRotation(vp.Get(), 0, rot != 0, (D3D11_VIDEO_PROCESSOR_ROTATION)rot);
        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE, st.pInputSurface = in.Get();
        return SUCCEEDED(vctx->VideoProcessorBlt(vp.Get(), out.Get(), 0, 1, &st));
    }
    // Gọi khi đang giữ m. resize: chỉ luồng giao diện được đổi cỡ (DXGI có thể gửi tin cho cửa sổ, luồng mạng làm thì kẹt chéo).
    bool present(bool resize) {
        if (!sc) return true;
        RECT r{};
        GetClientRect(hwnd, &r);
        int W = std::max<int>(1, r.right), H = std::max<int>(1, r.bottom);
        if (resize && (W != scw || H != sch)) {
            if (FAILED(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0))) return false;
            scw = W, sch = H;
        }
        ComPtr<ID3D11Texture2D> bb;
        return !last || (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) && draw(bb.Get(), scw, sch) && SUCCEEDED(sc->Present(0, 0)));
    }
    void redraw(int r = -1) {  // luồng giao diện: đổi cỡ cửa sổ, xoay
        std::lock_guard g(m);
        if (r >= 0) rot = r & 3;
        present(true);
    }
};

// ======================= Tiếng =======================
// PC gửi bản trộn đang phát ra loa (WASAPI loopback): 48 kHz, 2 kênh, 16 bit, không nén. ~1,5 Mbps, trễ thấp nhất và máy nào cũng phát
// được ngay. Cùng kênh với hình, byte đầu = 4. PC đang im lặng thì không gửi gì.
// shortcut: không nén; mạng dưới ~5 Mbps thì nên thêm AAC.
constexpr WAVEFORMATEX PCM{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
constexpr char SOUND = 4;

static ComPtr<IMMDevice> speaker(std::wstring& id) {  // loa mặc định; id: mã của nó, để biết khi người dùng đổi loa
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> d;
    WCHAR* s = nullptr;
    id.clear();
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d)) || FAILED(d->GetId(&s)))
        return nullptr;
    id = s;
    CoTaskMemFree(s);
    return d;
}
static bool speaker_changed(const std::wstring& id) {
    std::wstring now;
    speaker(now);
    return now != id;
}
static ComPtr<IAudioClient> open_speaker(DWORD flags, std::wstring& id) {  // Windows tự đổi sang định dạng PCM ở trên
    ComPtr<IAudioClient> ac;
    ComPtr<IMMDevice> d = speaker(id);
    if (!d || FAILED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)ac.GetAddressOf())) ||
        FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                              2000000, 0, &PCM, nullptr)))
        return nullptr;
    return ac;
}
// Lấy tiếng tới khi stop; on: máy điều khiển có đang bật tiếng không. send trả false là mất kết nối.
static void capture_sound(const std::atomic<bool>& stop, const std::atomic<bool>& on, const std::function<bool(const string&)>& send) {
    while (!stop) {
        std::wstring id;
        ComPtr<IAudioClient> ac;
        ComPtr<IAudioCaptureClient> cc;
        if (!on || !(ac = open_speaker(AUDCLNT_STREAMFLAGS_LOOPBACK, id)) || FAILED(ac->GetService(IID_PPV_ARGS(&cc))) || FAILED(ac->Start())) {
            for (int i = 0; i < 10 && !stop; i++) Sleep(on ? 100 : 20);  // chưa bật tiếng, hoặc PC không có loa nào
            continue;
        }
        size_t quiet = 0;  // số mẫu im lặng liên tiếp
        auto check = Clock::now();
        for (string m(1, SOUND); !stop && on;) {
            UINT32 n = 0;
            if (FAILED(cc->GetNextPacketSize(&n))) break;  // rút tai nghe: mở lại loa mới
            if (!n) {
                if (auto now = Clock::now(); now - check > std::chrono::seconds(1)) {
                    check = now;
                    if (speaker_changed(id)) break;
                }
                Sleep(4);
                continue;
            }
            BYTE* d;
            DWORD fl = 0;
            if (FAILED(cc->GetBuffer(&d, &n, &fl, nullptr, nullptr))) break;
            auto pcm = (const int16_t*)d;  // Windows đổi định dạng có thêm nhiễu ±1 cả khi không có tiếng gì
            bool silent = (fl & AUDCLNT_BUFFERFLAGS_SILENT) || std::all_of(pcm, pcm + n * 2, [](int16_t v) { return v >= -1 && v <= 1; });
            quiet = silent ? quiet + n : 0;
            if (quiet < 9600) m.append(silent ? string(n * 4, '\0') : string((char*)d, n * 4));  // im quá 0,2 giây thì thôi gửi
            cc->ReleaseBuffer(n);
            if (m.size() > 480 * 4) {  // từ 10 ms trở lên thì gửi
                if (!send(m)) return;
                m.resize(1);
            }
        }
    }
}
// Phát tiếng nhận được. Giữ đệm 40–120 ms: cạn thì chèn 40 ms im lặng cho khỏi rè, dồn nhiều thì bỏ bớt cho tiếng không trễ so với hình.
struct Speaker {
    ComPtr<IAudioClient> ac;
    ComPtr<IAudioRenderClient> rc;
    std::wstring id;
    UINT32 cap = 0;
    ULONGLONG check = 0;
    void play(const char* pcm, size_t bytes) {
        UINT32 n = (UINT32)(bytes / 4), pad = 0;
        ULONGLONG now = GetTickCount64();
        if (now - check > 1000) {  // mỗi giây: đổi loa, cắm tai nghe thì chuyển theo; chưa mở được thì thử lại
            check = now;
            if (rc && speaker_changed(id)) rc.Reset();
            if (!rc) {
                ac = open_speaker(0, id);
                if (!ac || FAILED(ac->GetService(IID_PPV_ARGS(&rc))) || FAILED(ac->GetBufferSize(&cap)) || FAILED(ac->Start())) rc.Reset();
            }
        }
        if (!rc || !n) return;
        if (FAILED(ac->GetCurrentPadding(&pad))) {  // loa vừa bị rút
            rc.Reset();
            return;
        }
        UINT32 pre = pad ? 0 : 1920;
        if (pad > 5760 || pad + pre + n > cap) return;
        BYTE* d;
        if (FAILED(rc->GetBuffer(pre + n, &d))) return;
        memset(d, 0, pre * 4), memcpy(d + pre * 4, pcm, n * 4);
        rc->ReleaseBuffer(pre + n, 0);
    }
};

// ======================= JSON tối thiểu (chỉ cho tin nhắn của trang) =======================
static size_t jfind(const string& m, const char* key) {
    string pat = string("\"") + key + "\":";
    for (size_t p = m.find(pat); p != string::npos; p = m.find(pat, p + 1)) {
        size_t bs = 0;
        while (p > bs && m[p - 1 - bs] == '\\') bs++;
        if (bs % 2 == 0) return std::min(m.find_first_not_of(" \t\r\n", p + pat.size()), m.size());  // " không bị escape: đúng là khoá
    }
    return string::npos;
}
static void put_utf8(string& o, uint32_t c) {
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) o += (char)(0xC0 | c >> 6), o += (char)(0x80 | (c & 63));
    else if (c < 0x10000) o += (char)(0xE0 | c >> 12), o += (char)(0x80 | (c >> 6 & 63)), o += (char)(0x80 | (c & 63));
    else o += (char)(0xF0 | c >> 18), o += (char)(0x80 | (c >> 12 & 63)), o += (char)(0x80 | (c >> 6 & 63)), o += (char)(0x80 | (c & 63));
}
static bool jstr(const string& m, const char* key, string& o) {
    size_t p = jfind(m, key);
    if (p == string::npos || p >= m.size() || m[p] != '"') return false;
    o.clear();
    for (p++; p < m.size();) {
        char c = m[p++];
        if (c == '"') return true;
        if (c != '\\') { o += c; continue; }
        if (p >= m.size()) return false;
        c = m[p++];
        if (c == 'u') {
            auto hex = [&](uint32_t& v) {  // tin chưa xác thực: \u sai không được làm sập app (stoul ném lỗi)
                if (p + 4 > m.size() || !std::all_of(m.begin() + p, m.begin() + p + 4, [](char c) { return isxdigit((unsigned char)c); })) return false;
                v = std::stoul(m.substr(p, 4), nullptr, 16); p += 4; return true;
            };
            uint32_t cp, lo;
            if (!hex(cp)) return false;
            if (cp >= 0xD800 && cp < 0xDC00 && m.compare(p, 2, "\\u") == 0 && (p += 2, hex(lo))) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            put_utf8(o, cp);
        } else o += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
    }
    return false;
}
static bool jnum(const string& m, const char* key, double& v) {
    size_t p = jfind(m, key);
    if (p == string::npos) return false;
    char* e;
    v = strtod(m.c_str() + p, &e);
    return e != m.c_str() + p && std::isfinite(v);
}
static string jesc(const string& s) {
    string o;
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t') o += '\\', o += c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
        else if (c == '"' || c == '\\') o += '\\', o += c;
        else if ((unsigned char)c >= 0x20) o += c;
    }
    return o;
}

// ======================= Điều khiển (SendInput) =======================
static const std::map<string, WORD> VK = {
    {"BACK", 8}, {"TAB", 9}, {"ENTER", 13}, {"SHIFT", 16}, {"CTRL", 17}, {"ALT", 18}, {"PAUSE", 19}, {"CAPS", 20},
    {"ESC", 27}, {"SPACE", 32}, {"PGUP", 33}, {"PGDN", 34}, {"END", 35}, {"HOME", 36}, {"LEFT", 37}, {"UP", 38},
    {"RIGHT", 39}, {"DOWN", 40}, {"PRTSC", 44}, {"INS", 45}, {"DEL", 46}, {"WIN", 91}, {"MENU", 93},
    {"LSHIFT", 160}, {"RSHIFT", 161}, {"LCTRL", 162}, {"RCTRL", 163}, {"LALT", 164}, {"RALT", 165},
    {";", 186}, {"=", 187}, {",", 188}, {"-", 189}, {".", 190}, {"/", 191}, {"`", 192}, {"[", 219}, {"\\", 220},
    {"]", 221}, {"'", 222}};
static bool extended(WORD vk) { return (vk >= 33 && vk <= 46 && vk != 44) || vk == 91 || vk == 93 || vk == 163 || vk == 165; }
static INPUT mouse_in(DWORD f, LONG dx = 0, LONG dy = 0, LONG data = 0) {
    INPUT i{};
    i.type = INPUT_MOUSE, i.mi.dx = dx, i.mi.dy = dy, i.mi.mouseData = (DWORD)data, i.mi.dwFlags = f;
    return i;
}
static INPUT key_in(WORD vk, WORD scan, DWORD f) {
    INPUT i{};
    i.type = INPUT_KEYBOARD, i.ki.wVk = vk, i.ki.wScan = scan, i.ki.dwFlags = f;
    return i;
}
// "CTRL+SHIFT+ESC" / "W" / "LMB" / "WHEELUP"; nhả theo thứ tự ngược
static bool combo(string keys, bool down, std::vector<INPUT>& out) {
    std::transform(keys.begin(), keys.end(), keys.begin(), ::toupper);
    std::vector<INPUT> v;
    std::stringstream ss(keys);
    for (string k; std::getline(ss, k, '+');) {
        k.erase(0, k.find_first_not_of(' '));
        k.erase(k.find_last_not_of(' ') + 1);
        if (k == "LMB") v.push_back(mouse_in(down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP));
        else if (k == "RMB") v.push_back(mouse_in(down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP));
        else if (k == "MMB") v.push_back(mouse_in(down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP));
        else if (k == "X1MB" || k == "X2MB")  // nút bên hông chuột (lùi, tới)
            v.push_back(mouse_in(down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP, 0, 0, k[1] == '1' ? XBUTTON1 : XBUTTON2));
        else if (k == "WHEELUP" || k == "WHEELDOWN") { if (down) v.push_back(mouse_in(MOUSEEVENTF_WHEEL, 0, 0, k == "WHEELUP" ? 120 : -120)); }
        else {
            int fn = k.size() >= 2 && k.size() <= 3 && k[0] == 'F' && isdigit((unsigned char)k[1]) ? atoi(k.c_str() + 1) : 0;
            int raw = k.starts_with("VK") && k.size() <= 5 ? atoi(k.c_str() + 2) : 0;  // phím không có tên riêng (bàn phím số, NumLock...)
            WORD vk = VK.count(k) ? VK.at(k) : k.size() == 1 && isalnum((unsigned char)k[0]) ? (WORD)k[0]
                    : fn >= 1 && fn <= 24 ? (WORD)(VK_F1 + fn - 1) : raw >= VK_BACK && raw < 255 ? (WORD)raw : 0;
            if (!vk) return false;
            // Gửi scan code như bàn phím thật: game DirectInput/raw input bỏ qua phím chỉ có mã VK
            UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
            DWORD f = down ? 0 : KEYEVENTF_KEYUP;
            // mũi tên, Home, Del... trùng scan code với bàn phím số: thiếu cờ extended thì game nhận thành phím số
            if (sc) f |= KEYEVENTF_SCANCODE;
            if ((sc & 0xFF00) == 0xE000 || extended(vk)) f |= KEYEVENTF_EXTENDEDKEY;
            v.push_back(key_in(vk, (WORD)(sc & 0xFF), f));
        }
    }
    if (!down) std::reverse(v.begin(), v.end());
    out.insert(out.end(), v.begin(), v.end());
    return true;
}
// Chiều ngược lại, cho cửa sổ Điều khiển PC khác: mã phím Windows -> tên phím mà combo() của PC kia hiểu.
static string key_name(UINT vk) {
    for (auto& [n, v] : VK) if (v == vk) return n;
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return string(1, (char)vk);
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    return "VK" + std::to_string(vk);
}
// mon: màn hình đang phát khi không phải màn hình chính (toạ độ trên desktop ảo)
static bool translate(const string& m, std::vector<INPUT>& out, const RECT* mon = nullptr) {
    string t, s;
    double x, y, d;
    if (!jstr(m, "t", t)) return false;
    if (t == "k") return jstr(m, "keys", s) && jnum(m, "d", d) && combo(s, d != 0, out);
    if (t == "m" && jnum(m, "x", x) && jnum(m, "y", y)) {  // tuyệt đối 0..1 trên vùng đang phát
        x = std::clamp(x, 0.0, 1.0), y = std::clamp(y, 0.0, 1.0);
        if (mon && (mon->left || mon->top)) {  // màn hình phụ: quy ra desktop ảo (gồm mọi màn hình)
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = std::max(2, GetSystemMetrics(SM_CXVIRTUALSCREEN)), vh = std::max(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
            double px = mon->left + x * (mon->right - mon->left - 1), py = mon->top + y * (mon->bottom - mon->top - 1);
            out.push_back(mouse_in(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                                   lround((px - vx) * 65535 / (vw - 1)), lround((py - vy) * 65535 / (vh - 1))));
            return true;
        }
        out.push_back(mouse_in(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, lround(x * 65535), lround(y * 65535)));
        return true;
    }
    if (t == "r" && jnum(m, "dx", x) && jnum(m, "dy", y)) return out.push_back(mouse_in(MOUSEEVENTF_MOVE, lround(x), lround(y))), true;
    if (t == "w" && jnum(m, "dy", y)) {
        out.push_back(mouse_in(MOUSEEVENTF_WHEEL, 0, 0, lround(y)));
        if (jnum(m, "dx", x) && x) out.push_back(mouse_in(MOUSEEVENTF_HWHEEL, 0, 0, lround(x)));
        return true;
    }
    if (t == "text" && jstr(m, "s", s)) {
        std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), 0);
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
        for (wchar_t u : w)  // KEYEVENTF_UNICODE nhận từng đơn vị UTF-16 (emoji = 2)
            out.push_back(key_in(0, u, KEYEVENTF_UNICODE)), out.push_back(key_in(0, u, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP));
        return true;
    }
    return false;
}

// ======================= Chứng chỉ tự ký (trong kho CurrentUser\My) =======================
static std::vector<string> local_ips() {
    std::vector<string> ips{"127.0.0.1"};
    char host[256];
    addrinfo hints{}, *r = nullptr;
    hints.ai_family = AF_INET;
    if (!gethostname(host, sizeof host) && !getaddrinfo(host, nullptr, &hints, &r)) {
        for (auto* p = r; p; p = p->ai_next) {
            char b[32];
            inet_ntop(AF_INET, &((sockaddr_in*)p->ai_addr)->sin_addr, b, sizeof b);
            if (std::find(ips.begin(), ips.end(), b) == ips.end()) ips.push_back(b);
        }
        freeaddrinfo(r);
    }
    return ips;
}
// Tailscale cấp IP trong dải CGNAT 100.64.0.0/10.
static bool is_tailscale(const string& ip) {
    int a = 0, b = 0;
    return sscanf(ip.c_str(), "%d.%d", &a, &b) == 2 && a == 100 && b >= 64 && b < 128;
}
// Địa chỉ iPhone có thể dùng: LAN trước (nhanh nhất ở nhà), Tailscale sau (khi ở ngoài).
// Card mạng ảo không ra ngoài (WSL, Hyper-V, Docker, VMware, VirtualBox): IP của nó thiết bị khác không tới được,
// chỉ làm mã QR dày khó quét và làm app thử thêm địa chỉ chết. Nhận biết: tên card ảo và không có gateway.
static bool virtual_name(const std::wstring& d) {  // tách riêng để self-test
    for (auto k : {L"vEthernet", L"Hyper-V", L"WSL", L"Docker", L"VMware", L"VirtualBox"}) if (d.find(k) != std::wstring::npos) return true;
    return false;
}
static bool virtual_ip(const string& ip) {
    ULONG n = 32 << 10;
    std::vector<uint8_t> buf(n);
    auto* a = (IP_ADAPTER_ADDRESSES*)buf.data();
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &n) != NO_ERROR) return false;
    for (; a; a = a->Next)
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            char b[32];
            inet_ntop(AF_INET, &((sockaddr_in*)u->Address.lpSockaddr)->sin_addr, b, sizeof b);
            if (ip != b) continue;
            if (a->FirstGatewayAddress) return false;
            return virtual_name(std::wstring(a->FriendlyName) + L" " + a->Description);
        }
    return false;
}
static std::vector<string> reachable_ips() {
    if (g_test) return {"192.168.1.5"};
    std::vector<string> v;
    for (auto& ip : local_ips()) if (ip != "127.0.0.1" && (is_tailscale(ip) || !virtual_ip(ip))) v.push_back(ip);
    std::stable_partition(v.begin(), v.end(), [](const string& ip) { return !is_tailscale(ip); });
    return v;
}
// Bitrate thích ứng kiểu TCP (giảm nhân, tăng cộng). busy = tỉ lệ thời gian trong một giây bị kẹt khi gửi hình.
// Kẹt quá nửa giây thì hạ 30%; thông thoáng 2 giây liền thì nâng 20%, không vượt mức người dùng chọn.
static int adapt_bitrate(int cur, int max_mbps, double busy, int& calm) {
    if (busy > 0.5) { calm = 0; return std::max(2, cur * 7 / 10); }
    if (busy >= 0.15 || cur >= max_mbps) { calm = 0; return cur; }
    if (++calm < 2) return cur;
    calm = 0;
    return std::min(max_mbps, cur + std::max(1, cur / 5));
}

static std::vector<in_addr> cert_ips(PCCERT_CONTEXT c) {  // các địa chỉ ghi trong chứng chỉ
    std::vector<in_addr> v;
    PCERT_EXTENSION e = CertFindExtension(szOID_SUBJECT_ALT_NAME2, c->pCertInfo->cExtension, c->pCertInfo->rgExtension);
    CERT_ALT_NAME_INFO* info;
    DWORD n;
    if (!e || !CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, e->Value.pbData, e->Value.cbData,
                                   CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &n))
        return v;
    for (DWORD i = 0; i < info->cAltEntry; i++)
        if (auto& a = info->rgAltEntry[i]; a.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS && a.IPAddress.cbData == 4)
            memcpy(&v.emplace_back(), a.IPAddress.pbData, 4);
    LocalFree(info);
    return v;
}
static void add_ip(std::vector<in_addr>& v, in_addr a) {
    if (std::none_of(v.begin(), v.end(), [&](auto& x) { return x.s_addr == a.s_addr; })) v.push_back(a);
}
static bool cert_ok(PCCERT_CONTEXT c, const std::vector<string>& ips) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    if (CompareFileTime(&c->pCertInfo->NotAfter, &now) <= 0) return false;
    auto has = cert_ips(c);
    return std::all_of(ips.begin(), ips.end(), [&](auto& ip) {
        in_addr a;
        inet_pton(AF_INET, ip.c_str(), &a);
        return std::any_of(has.begin(), has.end(), [&](auto& x) { return x.s_addr == a.s_addr; });
    });
}
// Thiết bị ghim SHA-256 của chứng chỉ, nên mỗi lần làm chứng chỉ mới là iPhone, TV, PC khác đều hỏi tin lại. Để hiếm khi phải làm:
// ghi sẵn cả dải /24 của mạng nhà (router cấp IP khác vẫn đúng), và giữ địa chỉ của các mạng từng dùng (máy xách tay).
static std::vector<in_addr> cert_cover(const std::vector<string>& ips, const std::vector<in_addr>& old) {
    std::vector<in_addr> v;
    for (auto& ip : ips) {
        in_addr a;
        inet_pton(AF_INET, ip.c_str(), &a);
        add_ip(v, a);
        BYTE b1 = a.S_un.S_un_b.s_b1, b2 = a.S_un.S_un_b.s_b2;
        if (b1 == 10 || (b1 == 192 && b2 == 168) || (b1 == 172 && b2 >= 16 && b2 < 32))
            for (int i = 1; i < 255; i++) a.S_un.S_un_b.s_b4 = (BYTE)i, add_ip(v, a);
    }
    for (auto& a : old) if (v.size() < 1100) add_ip(v, a);  // khoảng 4 mạng, 6 byte một địa chỉ
    return v;
}
static PCCERT_CONTEXT ensure_cert(const std::wstring& cn, const std::vector<string>& ips, bool& created) {
    created = false;
    HCERTSTORE st = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    if (!st) return nullptr;
    PCCERT_CONTEXT c = nullptr, good = nullptr;
    std::vector<PCCERT_CONTEXT> stale;
    while ((c = CertFindCertificateInStore(st, X509_ASN_ENCODING, 0, CERT_FIND_SUBJECT_STR_W, cn.c_str(), c)))
        (!good && cert_ok(c, ips) ? good : stale.emplace_back()) = CertDuplicateCertificateContext(c);
    std::vector<in_addr> addrs;
    for (auto s : stale) {
        for (auto& a : cert_ips(s)) add_ip(addrs, a);
        CertDeleteCertificateFromStore(s);
    }
    if (good) return CertCloseStore(st, 0), good;

    std::wstring keyname = L"RemoteDesk-" + cn;
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    DWORD bits = 2048;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) ||
        NCryptCreatePersistedKey(prov, &key, BCRYPT_RSA_ALGORITHM, keyname.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG) ||
        NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0) || NCryptFinalizeKey(key, 0))
        return CertCloseStore(st, 0), nullptr;

    std::wstring dn = L"CN=" + cn;
    DWORD nlen = 0;
    CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &nlen, nullptr);
    std::vector<BYTE> nb(nlen);
    CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, nb.data(), &nlen, nullptr);
    CERT_NAME_BLOB name{nlen, nb.data()};

    addrs = cert_cover(ips, addrs);
    std::vector<CERT_ALT_NAME_ENTRY> alt(1 + addrs.size());
    alt[0].dwAltNameChoice = CERT_ALT_NAME_DNS_NAME, alt[0].pwszDNSName = (LPWSTR)L"localhost";
    for (size_t i = 0; i < addrs.size(); i++)
        alt[i + 1].dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS, alt[i + 1].IPAddress = {4, (BYTE*)&addrs[i]};
    CERT_ALT_NAME_INFO san{(DWORD)alt.size(), alt.data()};
    LPSTR eku_oid = (LPSTR)szOID_PKIX_KP_SERVER_AUTH;
    CERT_ENHKEY_USAGE eku{1, &eku_oid};
    CERT_BASIC_CONSTRAINTS2_INFO bc{TRUE, FALSE, 0};  // CA để iOS cho bật "tin cậy hoàn toàn"
    BYTE* enc[3];
    DWORD el[3];
    CryptEncodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, &san, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &enc[0], &el[0]);
    CryptEncodeObjectEx(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &eku, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &enc[1], &el[1]);
    CryptEncodeObjectEx(X509_ASN_ENCODING, X509_BASIC_CONSTRAINTS2, &bc, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &enc[2], &el[2]);
    CERT_EXTENSION ext[3] = {{(LPSTR)szOID_SUBJECT_ALT_NAME2, FALSE, {el[0], enc[0]}},
                             {(LPSTR)szOID_ENHANCED_KEY_USAGE, FALSE, {el[1], enc[1]}},
                             {(LPSTR)szOID_BASIC_CONSTRAINTS2, TRUE, {el[2], enc[2]}}};
    CERT_EXTENSIONS exts{3, ext};
    CRYPT_KEY_PROV_INFO kpi{(LPWSTR)keyname.c_str(), (LPWSTR)MS_KEY_STORAGE_PROVIDER, 0, 0, 0, nullptr, 0};
    CRYPT_ALGORITHM_IDENTIFIER alg{(LPSTR)szOID_RSA_SHA256RSA, {}};
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    auto shift = [&](int64_t days) {
        ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
        u.QuadPart += days * 864000000000LL;
        FILETIME f{u.LowPart, u.HighPart};
        SYSTEMTIME s;
        FileTimeToSystemTime(&f, &s);
        return s;
    };
    SYSTEMTIME t0 = shift(-1), t1 = shift(800);  // iOS từ chối chứng chỉ > 825 ngày
    PCCERT_CONTEXT nc = CertCreateSelfSignCertificate(key, &name, 0, &kpi, &alg, &t0, &t1, &exts);
    for (auto p : enc) LocalFree(p);
    NCryptFreeObject(key);
    NCryptFreeObject(prov);
    if (nc) {
        CertAddCertificateContextToStore(st, nc, CERT_STORE_ADD_REPLACE_EXISTING, &good);
        CertFreeCertificateContext(nc);
        created = true;
    }
    CertCloseStore(st, 0);
    return good;
}
static void delete_cert(PCCERT_CONTEXT c, const std::wstring& cn) {
    HCERTSTORE st = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    PCCERT_CONTEXT f = st ? CertFindCertificateInStore(st, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, c, nullptr) : nullptr;
    if (f) CertDeleteCertificateFromStore(f);
    if (st) CertCloseStore(st, 0);
    NCRYPT_PROV_HANDLE prov;
    NCRYPT_KEY_HANDLE key;
    if (!NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0)) {
        if (!NCryptOpenKey(prov, &key, (L"RemoteDesk-" + cn).c_str(), 0, 0)) NCryptDeleteKey(key, 0);
        NCryptFreeObject(prov);
    }
}

// ======================= TLS (Schannel) + WebSocket =======================
static bool send_all(SOCKET s, const char* p, size_t n) {
    while (n) {
        int k = ::send(s, p, (int)std::min<size_t>(n, 1 << 20), 0);
        if (k <= 0) return false;
        p += k, n -= k;
    }
    return true;
}
struct Tls {
    SOCKET s;
    bool client = false;  // nối tới PC khác (cửa sổ Điều khiển PC); chứng chỉ do nơi gọi tự so với bản đã ghim
    CtxtHandle ctx{};
    bool has_ctx = false;
    SecPkgContext_StreamSizes sz{};
    string in, plain;  // in: bản mã chưa giải, plain: dữ liệu đã giải chưa đọc
    std::mutex wmu;
    explicit Tls(SOCKET s_, bool client_ = false) : s(s_), client(client_) {}
    ~Tls() { if (has_ctx) DeleteSecurityContext(&ctx); }
    bool recv_more() {
        char b[16384];
        int n = ::recv(s, b, sizeof b, 0);
        if (n <= 0) return false;
        in.append(b, n);
        return true;
    }
    string peer_hash();  // SHA-256 chứng chỉ của máy chủ, để ghim
    bool handshake() {  // cũng dùng cho tin sau bắt tay của TLS 1.3 (khi đó "in" đã có sẵn dữ liệu)
        bool more = in.empty() && !(client && !has_ctx);  // máy khách gửi trước
        for (;;) {
            if (more && !recv_more()) return false;
            SecBuffer ib[2] = {{(ULONG)in.size(), SECBUFFER_TOKEN, in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBuffer ob[1] = {{0, SECBUFFER_TOKEN, nullptr}};
            SecBufferDesc id{SECBUFFER_VERSION, 2, ib}, od{SECBUFFER_VERSION, 1, ob};
            ULONG attr;
            SECURITY_STATUS r = client
                ? InitializeSecurityContextW(&g_ccred, has_ctx ? &ctx : nullptr, nullptr,
                    ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_EXTENDED_ERROR |
                    ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION, 0, 0, in.empty() ? nullptr : &id, 0,
                    has_ctx ? nullptr : &ctx, &od, &attr, nullptr)
                : AcceptSecurityContext(&g_cred, has_ctx ? &ctx : nullptr, &id,
                    ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR |
                    ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM, 0, has_ctx ? nullptr : &ctx, &od, &attr, nullptr);
            if (r == SEC_E_INCOMPLETE_MESSAGE) { more = true; continue; }
            if (ob[0].pvBuffer) {
                bool ok = send_all(s, (char*)ob[0].pvBuffer, ob[0].cbBuffer);
                FreeContextBuffer(ob[0].pvBuffer);
                if (!ok) return false;
            }
            if (r != SEC_E_OK && r != SEC_I_CONTINUE_NEEDED) return false;
            has_ctx = true;
            in = ib[1].BufferType == SECBUFFER_EXTRA ? in.substr(in.size() - ib[1].cbBuffer) : string();
            if (r == SEC_E_OK) return QueryContextAttributes(&ctx, SECPKG_ATTR_STREAM_SIZES, &sz) == SEC_E_OK;
            more = in.empty();
        }
    }
    bool fill() {  // giải thêm một bản ghi vào plain
        for (;;) {
            if (!in.empty()) {
                SecBuffer b[4] = {{(ULONG)in.size(), SECBUFFER_DATA, in.data()}, {}, {}, {}};
                SecBufferDesc d{SECBUFFER_VERSION, 4, b};
                SECURITY_STATUS r = DecryptMessage(&ctx, &d, 0, nullptr);
                if (r == SEC_E_OK || r == SEC_I_RENEGOTIATE) {
                    string extra;
                    for (auto& x : b) {
                        if (x.BufferType == SECBUFFER_DATA) plain.append((char*)x.pvBuffer, x.cbBuffer);
                        if (x.BufferType == SECBUFFER_EXTRA) extra.assign((char*)x.pvBuffer, x.cbBuffer);
                    }
                    in = extra;
                    if (r == SEC_E_OK) return true;
                    if (in.empty() || !handshake()) return false;  // TLS 1.3: tin sau bắt tay (vd. KeyUpdate) đưa lại cho Schannel
                    continue;
                }
                if (r != SEC_E_INCOMPLETE_MESSAGE) return false;  // hết phiên hoặc lỗi
            }
            if (!recv_more()) return false;
        }
    }
    bool need(size_t n) {
        while (plain.size() < n) if (!fill()) return false;
        return true;
    }
    bool send(const char* p, size_t n) {
        std::lock_guard g(wmu);
        std::vector<char> buf(sz.cbHeader + sz.cbMaximumMessage + sz.cbTrailer);
        while (n) {
            ULONG k = (ULONG)std::min<size_t>(n, sz.cbMaximumMessage);
            memcpy(buf.data() + sz.cbHeader, p, k);
            SecBuffer b[4] = {{sz.cbHeader, SECBUFFER_STREAM_HEADER, buf.data()}, {k, SECBUFFER_DATA, buf.data() + sz.cbHeader},
                              {sz.cbTrailer, SECBUFFER_STREAM_TRAILER, buf.data() + sz.cbHeader + k}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            if (EncryptMessage(&ctx, 0, &d, 0) != SEC_E_OK || !send_all(s, buf.data(), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer))
                return false;
            p += k, n -= k;
        }
        return true;
    }
};

static string sha1_b64(const string& s) {
    BCRYPT_ALG_HANDLE a;
    BCRYPT_HASH_HANDLE h;
    UCHAR d[20];
    BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, nullptr, 0);
    BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0);
    BCryptHashData(h, (PUCHAR)s.data(), (ULONG)s.size(), 0);
    BCryptFinishHash(h, d, 20, 0);
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(a, 0);
    char out[64];
    DWORD n = sizeof out;
    CryptBinaryToStringA(d, 20, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out, &n);
    return string(out, n);
}
static string ws_accept(const string& key) { return sha1_b64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"); }
static string ws_frame(int op, const string& p, bool mask = false) {
    string h(1, (char)(0x80 | op));
    const int m = mask ? 0x80 : 0;
    if (p.size() < 126) h += (char)(m | p.size());
    else if (p.size() < 65536) h += (char)(m | 126), h += (char)(p.size() >> 8), h += (char)p.size();
    else { h += (char)(m | 127); for (int i = 7; i >= 0; i--) h += (char)(p.size() >> (8 * i)); }
    if (!mask) return h + p;
    char k[4];
    BCryptGenRandom(nullptr, (PUCHAR)k, 4, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    h.append(k, 4);
    for (size_t i = 0; i < p.size(); i++) h += (char)(p[i] ^ k[i & 3]);
    return h;
}
static bool ws_send(Tls& t, int op, const string& p) { string f = ws_frame(op, p, t.client); return t.send(f.data(), f.size()); }
// shortcut: không ghép tin nhắn phân mảnh (FIN=0); trình duyệt không phân mảnh tin nhắn nhỏ.
static bool ws_read(Tls& t, int& op, string& msg) {
    for (;;) {
        if (!t.need(2)) return false;
        auto u = [&](size_t i) { return (uint8_t)t.plain[i]; };
        op = u(0) & 15;
        uint64_t len = u(1) & 127;
        size_t hl = 2;
        if (len == 126) { if (!t.need(4)) return false; len = u(2) << 8 | u(3); hl = 4; }
        else if (len == 127) { if (!t.need(10)) return false; len = 0; for (int i = 0; i < 8; i++) len = len << 8 | u(2 + i); hl = 10; }
        bool masked = u(1) & 128;
        if (len > (t.client ? 32u << 20 : 1u << 20) || masked == t.client) return false;  // chỉ phía máy khách che mặt nạ
        size_t ml = masked ? 4 : 0;
        if (!t.need(hl + ml + len)) return false;
        msg.assign(t.plain, hl + ml, len);
        if (masked) for (size_t i = 0; i < len; i++) msg[i] ^= t.plain[hl + (i & 3)];
        t.plain.erase(0, hl + ml + len);
        if (op == 9) { if (!ws_send(t, 10, msg)) return false; continue; }
        if (op == 10) continue;
        return op != 8;
    }
}

// ======================= Mã QR =======================
// Bộ tạo mã QR nhỏ (ISO/IEC 18004: chế độ byte, mức sửa lỗi M, phiên bản 1–40), theo cách làm của qrcodegen (Nayuki).
// Dùng cho mã ghép iPhone hiện trên cửa sổ PC.
struct Qr {
    int size = 0;
    std::vector<char> m, fn;  // ô đen, ô thuộc mẫu cố định
    bool at(int x, int y) const { return m[y * size + x]; }
};
static const uint8_t QR_ECC[41] = {0,  10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26,
                                   26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28};
static const uint8_t QR_BLOCKS[41] = {0,  1,  1,  1,  2,  2,  4,  4,  4,  5,  5,  5,  8,  9,  9,  10, 10, 11, 13, 14, 16,
                                      17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49};
static int qr_raw(int v) {  // số ô chứa dữ liệu + mã sửa lỗi
    int r = (16 * v + 128) * v + 64;
    if (v >= 2) {
        int n = v / 7 + 2;
        r -= (25 * n - 10) * n - 55;
        if (v >= 7) r -= 36;
    }
    return r;
}
static uint8_t gf_mul(uint8_t x, uint8_t y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) z = ((z << 1) ^ ((z >> 7) * 0x11D)) ^ (((y >> i) & 1) * x);
    return (uint8_t)z;
}
static std::vector<uint8_t> rs_ecc(const std::vector<uint8_t>& data, int deg) {
    std::vector<uint8_t> div(deg), r(deg);
    div[deg - 1] = 1;
    for (int i = 0, root = 1; i < deg; i++, root = gf_mul((uint8_t)root, 2))
        for (int j = 0; j < deg; j++) div[j] = gf_mul(div[j], (uint8_t)root) ^ (j + 1 < deg ? div[j + 1] : 0);
    for (uint8_t b : data) {
        uint8_t f = b ^ r[0];
        r.erase(r.begin());
        r.push_back(0);
        for (int i = 0; i < deg; i++) r[i] ^= gf_mul(div[i], f);
    }
    return r;
}
// mask -1: tự chọn mẫu phủ ít điểm phạt nhất. Chuỗi quá dài (> 2331 byte) trả size 0.
static Qr qr_make(const string& text, int mask = -1) {
    int v = 1, n = (int)text.size();
    for (; v <= 40 && 4 + (v < 10 ? 8 : 16) + 8 * n > (qr_raw(v) / 8 - QR_ECC[v] * QR_BLOCKS[v]) * 8; v++) {}
    if (v > 40) return {};
    int cap = qr_raw(v) / 8 - QR_ECC[v] * QR_BLOCKS[v];
    std::vector<bool> bits;
    auto put = [&](uint32_t val, int len) { for (int i = len - 1; i >= 0; i--) bits.push_back((val >> i) & 1); };
    put(4, 4);
    put(n, v < 10 ? 8 : 16);
    for (unsigned char c : text) put(c, 8);
    put(0, std::min(4, cap * 8 - (int)bits.size()));
    put(0, (8 - bits.size() % 8) % 8);
    std::vector<uint8_t> data;
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) b = b << 1 | bits[i + j];
        data.push_back(b);
    }
    for (uint8_t pad = 0xEC; (int)data.size() < cap; pad ^= 0xEC ^ 0x11) data.push_back(pad);

    // Chia khối, thêm mã sửa lỗi Reed–Solomon, xen kẽ các khối
    int nb = QR_BLOCKS[v], ecl = QR_ECC[v], raw = qr_raw(v) / 8, nshort = nb - raw % nb, slen = raw / nb;
    std::vector<std::vector<uint8_t>> blocks;
    for (int i = 0, k = 0; i < nb; i++) {
        int len = slen - ecl + (i < nshort ? 0 : 1);
        std::vector<uint8_t> d(data.begin() + k, data.begin() + k + len);
        k += len;
        auto e = rs_ecc(d, ecl);
        if (i < nshort) d.push_back(0);
        d.insert(d.end(), e.begin(), e.end());
        blocks.push_back(d);
    }
    std::vector<uint8_t> cw;
    for (size_t i = 0; i < blocks[0].size(); i++)
        for (int j = 0; j < nb; j++)
            if (i != (size_t)(slen - ecl) || j >= nshort) cw.push_back(blocks[j][i]);

    Qr q;
    int s = q.size = v * 4 + 17;
    q.m.assign(s * s, 0), q.fn.assign(s * s, 0);
    auto set = [&](int x, int y, bool dark) { q.m[y * s + x] = dark, q.fn[y * s + x] = 1; };
    for (int i = 0; i < s; i++) set(6, i, i % 2 == 0), set(i, 6, i % 2 == 0);  // vạch thời gian
    std::pair<int, int> finders[] = {{3, 3}, {s - 4, 3}, {3, s - 4}};
    for (auto [cx, cy] : finders)  // ba ô vuông định vị
        for (int dy = -4; dy <= 4; dy++)
            for (int dx = -4; dx <= 4; dx++) {
                int d = std::max(abs(dx), abs(dy)), x = cx + dx, y = cy + dy;
                if (x >= 0 && x < s && y >= 0 && y < s) set(x, y, d != 2 && d != 4);
            }
    if (v > 1) {  // ô căn chỉnh
        int na = v / 7 + 2, step = (v * 8 + na * 3 + 5) / (na * 4 - 4) * 2;
        std::vector<int> pos{6};
        for (int i = 0; i < na - 1; i++) pos.insert(pos.begin() + 1, s - 7 - i * step);
        for (int i = 0; i < na; i++)
            for (int j = 0; j < na; j++) {
                if ((i == 0 && j == 0) || (i == 0 && j == na - 1) || (i == na - 1 && j == 0)) continue;
                for (int dy = -2; dy <= 2; dy++)
                    for (int dx = -2; dx <= 2; dx++) set(pos[i] + dx, pos[j] + dy, std::max(abs(dx), abs(dy)) != 1);
            }
    }
    auto format = [&](int msk) {  // mức M = 00, cộng mẫu phủ, BCH(15,5)
        int d = msk, r = d;
        for (int i = 0; i < 10; i++) r = (r << 1) ^ ((r >> 9) * 0x537);
        int b = (d << 10 | r) ^ 0x5412;
        auto bit = [b](int i) { return (b >> i) & 1; };
        for (int i = 0; i <= 5; i++) set(8, i, bit(i));
        set(8, 7, bit(6)), set(8, 8, bit(7)), set(7, 8, bit(8));
        for (int i = 9; i < 15; i++) set(14 - i, 8, bit(i));
        for (int i = 0; i < 8; i++) set(s - 1 - i, 8, bit(i));
        for (int i = 8; i < 15; i++) set(8, s - 15 + i, bit(i));
        set(8, s - 8, true);
    };
    format(0);
    if (v >= 7) {  // thông tin phiên bản, BCH(18,6)
        int r = v;
        for (int i = 0; i < 12; i++) r = (r << 1) ^ ((r >> 11) * 0x1F25);
        long b = (long)v << 12 | r;
        for (int i = 0; i < 18; i++) {
            bool bit = (b >> i) & 1;
            set(s - 11 + i % 3, i / 3, bit), set(i / 3, s - 11 + i % 3, bit);
        }
    }
    // Rải dữ liệu theo hình zíc zắc từ góc dưới phải, từng cặp cột
    size_t bi = 0;
    for (int right = s - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < s; vert++)
            for (int j = 0; j < 2; j++) {
                int x = right - j, y = ((right + 1) & 2) == 0 ? s - 1 - vert : vert;
                if (!q.fn[y * s + x] && bi < cw.size() * 8) q.m[y * s + x] = (cw[bi >> 3] >> (7 - (bi & 7))) & 1, bi++;
            }
    }
    auto apply = [&](int msk) {  // phủ mẫu: đảo ô dữ liệu theo công thức (đảo lần hai là bỏ phủ)
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++) {
                bool inv = msk == 0 ? (x + y) % 2 == 0 : msk == 1 ? y % 2 == 0 : msk == 2 ? x % 3 == 0 : msk == 3 ? (x + y) % 3 == 0
                         : msk == 4 ? (x / 3 + y / 2) % 2 == 0 : msk == 5 ? x * y % 2 + x * y % 3 == 0
                         : msk == 6 ? (x * y % 2 + x * y % 3) % 2 == 0 : ((x + y) % 2 + x * y % 3) % 2 == 0;
                if (inv && !q.fn[y * s + x]) q.m[y * s + x] ^= 1;
            }
    };
    // Điểm phạt N1–N4 của chuẩn: hàng dài cùng màu, khối 2×2, mẫu giống ô định vị, lệch tỉ lệ đen/trắng
    auto penalty = [&] {
        long p = 0, dark = 0;
        for (int pass = 0; pass < 2; pass++)
            for (int a = 0; a < s; a++) {
                int run = 0;
                uint32_t win = 0;
                for (int b = 0; b < s; b++) {
                    bool c = pass ? q.at(a, b) : q.at(b, a);
                    run = b && c == (pass ? q.at(a, b - 1) : q.at(b - 1, a)) ? run + 1 : 1;
                    if (run == 5) p += 3; else if (run > 5) p++;
                    win = (win << 1 | c) & 0x7FF;
                    if (b >= 10 && (win == 0x5D0 || win == 0x05D)) p += 40;
                }
            }
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++) {
                dark += q.at(x, y);
                if (x && y && q.at(x, y) == q.at(x - 1, y) && q.at(x, y) == q.at(x, y - 1) && q.at(x, y) == q.at(x - 1, y - 1)) p += 3;
            }
        long total = (long)s * s;
        return p + ((std::abs(dark * 20 - total * 10) + total - 1) / total - 1) * 10;
    };
    if (mask < 0) {
        long best = -1;
        for (int i = 0; i < 8; i++) {
            apply(i), format(i);
            long p = penalty();
            if (best < 0 || p < best) best = p, mask = i;
            apply(i);
        }
    }
    apply(mask), format(mask);
    return q;
}

// ======================= Chuyển file và cập nhật: hàm phụ =======================
#ifndef RD_VERSION
#define RD_VERSION "dev"  // build_host.sh đặt theo tag khi phát hành (VERSION=1.2.0)
#endif
// a mới hơn b? So từng số: "1.10.0" > "1.9.2", bỏ chữ v đầu. Bản tự build ("dev") không so được nên không bao giờ cập nhật.
static bool newer(const string& a, const string& b) {
    auto nums = [](const string& v) {
        std::vector<int> n;
        size_t i = v.find_first_of("0123456789");
        while (i < v.size() && isdigit((unsigned char)v[i])) {
            n.push_back(atoi(v.c_str() + i));
            i = v.find_first_not_of("0123456789", i);
            if (i >= v.size() || v[i] != '.') break;
            i++;
        }
        return n;
    };
    auto x = nums(a), y = nums(b);
    if (x.empty() || y.empty()) return false;
    x.resize(std::max(x.size(), y.size())), y.resize(x.size());
    return x > y;
}
struct Release { string tag, url, sha; };  // tag, link bộ cài, SHA-256 bộ cài GitHub tính sẵn
// JSON của api.github.com/repos/.../releases/latest: tìm asset bộ cài (*-Setup.exe). Mỗi asset kết thúc bằng
// browser_download_url, digest nằm trước nó trong cùng asset.
static bool parse_release(const string& js, Release& r) {
    if (!jstr(js, "tag_name", r.tag)) return false;
    size_t from = 0;
    for (size_t p; (p = js.find("\"browser_download_url\":", from)) != string::npos; from = p + 1) {
        if (!jstr(js.substr(p), "browser_download_url", r.url) || !r.url.ends_with("-Setup.exe")) continue;
        size_t d = js.rfind("\"digest\":", p);
        string dig;
        r.sha = d != string::npos && d >= from && jstr(js.substr(d), "digest", dig) && dig.starts_with("sha256:") ? dig.substr(7) : "";
        return r.url.starts_with("https://github.com/");
    }
    return false;
}
// Tên file iPhone gửi lên: bỏ đường dẫn và ký tự Windows cấm, tránh tên thiết bị (CON, NUL...), không để rỗng.
static string safe_name(string n) {
    size_t sl = n.find_last_of("/\\");
    if (sl != string::npos) n.erase(0, sl + 1);
    string o;
    for (unsigned char c : n) o += c < 32 || strchr("<>:\"|?*", c) ? '_' : (char)c;
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    o.erase(0, std::min(o.find_first_not_of(' '), o.size()));
    if (o.size() > 180) {  // giữ đuôi file, cắt đúng ranh giới ký tự UTF-8
        size_t d = o.rfind('.');
        string ext = d != string::npos && o.size() - d <= 10 ? o.substr(d) : "";
        size_t k = 180 - ext.size();
        while (k && ((unsigned char)o[k] & 0xC0) == 0x80) k--;
        o = o.substr(0, k) + ext;
    }
    string stem = o.substr(0, o.find('.'));
    std::transform(stem.begin(), stem.end(), stem.begin(), ::toupper);
    static const char* dev[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                                "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (auto x : dev) if (stem == x) o = "_" + o;
    return o.empty() ? "file" : o;
}
static string url_dec(const string& s) {
    string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]))
            o += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16), i += 2;
        else o += s[i];
    }
    return o;
}
static string qparam(const string& q, const string& key) {  // "a=1&name=x" -> giá trị (chưa giải mã %)
    for (size_t p = 0; p <= q.size();) {
        size_t e = q.find('&', p);
        if (e == string::npos) e = q.size();
        if (q.compare(p, key.size() + 1, key + "=") == 0) return q.substr(p + key.size() + 1, e - p - key.size() - 1);
        p = e + 1;
    }
    return "";
}
static string header(const string& req, const string& low, const string& name) {  // name viết thường
    size_t p = low.find("\r\n" + name + ":");
    if (p == string::npos) return "";
    p += name.size() + 3;
    string v = req.substr(p, req.find("\r\n", p) - p);
    v.erase(0, std::min(v.find_first_not_of(" \t"), v.size()));
    v.erase(v.find_last_not_of(" \t") + 1);
    return v;
}
static string human(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1024 && i < 4) v /= 1024, i++;
    char s[32];
    snprintf(s, sizeof s, i ? "%.1f %s" : "%.0f %s", v, u[i]);
    return s;
}

// ======================= Khoá thiết bị và chống dò =======================
// Đăng nhập đúng tài khoản thì PC cấp cho thiết bị đó một khoá 256-bit (iPhone cất trong Keychain).
// Các lần sau thiết bị vào thẳng bằng khoá, không gửi lại mật khẩu. Đổi tài khoản hoặc "Đăng xuất hết" thì mọi khoá mất hiệu lực.
static std::mutex g_devmu;
static std::vector<string> g_devices;  // SHA-256 (hex) của khoá đã cấp, cũ trước mới sau
static std::wstring g_devfile;         // remote_devices.txt cạnh exe

static string hexs(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    string s;
    for (size_t i = 0; i < n; i++) s += d[p[i] >> 4], s += d[p[i] & 15];
    return s;
}
static string sha256_hex(const string& s) {
    BCRYPT_ALG_HANDLE a;
    BCRYPT_HASH_HANDLE h;
    UCHAR d[32];
    BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0);
    BCryptHashData(h, (PUCHAR)s.data(), (ULONG)s.size(), 0);
    BCryptFinishHash(h, d, 32, 0);
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(a, 0);
    return hexs(d, 32);
}
string Tls::peer_hash() {
    PCCERT_CONTEXT c = nullptr;
    if (QueryContextAttributes(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &c) != SEC_E_OK || !c) return "";
    string h = sha256_hex(string((const char*)c->pbCertEncoded, c->cbCertEncoded));
    CertFreeCertificateContext(c);
    return h;
}
static void save_devices() {  // gọi khi đang giữ g_devmu
    std::ofstream f(std::filesystem::path(g_devfile), std::ios::binary);
    for (auto& d : g_devices) f << d << "\n";
}
static void load_devices() {
    std::lock_guard g(g_devmu);
    g_devices.clear();
    std::stringstream ss(read_file(g_devfile));
    for (string l; std::getline(ss, l);) if (l.size() >= 64) g_devices.push_back(l.substr(0, 64));
}
static string issue_token() {
    uint8_t r[32];
    BCryptGenRandom(nullptr, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    string tok = hexs(r, sizeof r);
    std::lock_guard g(g_devmu);
    g_devices.push_back(sha256_hex(tok));
    if (g_devices.size() > 32) g_devices.erase(g_devices.begin());  // giữ 32 lần ghép gần nhất
    save_devices();
    return tok;
}
static bool token_ok(const string& tok) {
    if (tok.size() != 64) return false;
    string h = sha256_hex(tok);
    std::lock_guard g(g_devmu);
    return std::find(g_devices.begin(), g_devices.end(), h) != g_devices.end();
}
static void forget_devices() {
    std::lock_guard g(g_devmu);
    g_devices.clear();
    save_devices();
}
static size_t device_count() {
    std::lock_guard g(g_devmu);
    return g_devices.size();
}

// Ghép bằng mã QR: cửa sổ PC hiện mã chứa địa chỉ, chứng chỉ và một mã 128-bit dùng một lần (tối đa 10 phút, đóng hộp là
// hết hiệu lực). iPhone quét là được cấp khoá thiết bị như đăng nhập đúng mật khẩu. Chỉ ai nhìn thấy màn hình PC mới có mã,
// nên nhận từ mọi địa chỉ, kể cả Internet.
static std::mutex g_pairmu;
static string g_pair;  // mã đang hiện; rỗng = không ghép
static ULONGLONG g_pair_until;
static string pair_start() {
    uint8_t r[16];
    BCryptGenRandom(nullptr, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    std::lock_guard g(g_pairmu);
    g_pair_until = GetTickCount64() + 10 * 60 * 1000;
    return g_pair = hexs(r, sizeof r);
}
static void pair_stop() {
    std::lock_guard g(g_pairmu);
    g_pair.clear();
}
static bool pair_active() {
    std::lock_guard g(g_pairmu);
    return !g_pair.empty() && GetTickCount64() < g_pair_until;
}
// Đúng mã thì xoá ngay (dùng một lần). So hết chuỗi để thời gian trả lời không lộ đúng được bao nhiêu ký tự.
static bool pair_ok(const string& code) {
    std::lock_guard g(g_pairmu);
    if (g_pair.empty() || GetTickCount64() >= g_pair_until || code.size() != g_pair.size()) return false;
    int diff = 0;
    for (size_t i = 0; i < code.size(); i++) diff |= code[i] ^ g_pair[i];
    if (diff) return false;
    g_pair.clear();
    return true;
}

// Địa chỉ riêng: LAN, hotspot iPhone, Tailscale/CGNAT, máy này.
static bool is_private(const string& ip) {
    int a = 0, b = 0;
    if (sscanf(ip.c_str(), "%d.%d", &a, &b) != 2) return false;
    return a == 10 || a == 127 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b < 32) || (a == 169 && b == 254) ||
           (a == 100 && b >= 64 && b < 128);
}

// Sai 5 lần thì khoá địa chỉ đó 5 phút, mỗi lần sai thêm khoá gấp đôi (tối đa một ngày).
static std::mutex g_failmu;
static std::map<string, std::pair<int, Clock::time_point>> g_fail;
static bool auth_locked(const string& ip) {
    std::lock_guard g(g_failmu);
    auto it = g_fail.find(ip);
    return it != g_fail.end() && Clock::now() < it->second.second;
}
static void auth_failed(const string& ip) {
    std::lock_guard g(g_failmu);
    if (g_fail.size() > 4096)  // máy quét Internet: bỏ các địa chỉ đã hết khoá
        for (auto it = g_fail.begin(); it != g_fail.end();) it = Clock::now() >= it->second.second ? g_fail.erase(it) : std::next(it);
    auto& [n, until] = g_fail[ip];
    if (++n >= 5) {
        int mins = std::min(5 << std::min(n - 5, 8), 24 * 60);
        until = Clock::now() + std::chrono::minutes(mins);
        logf("Khoá %s trong %d phút vì sai %d lần", ip.c_str(), mins, n);
    }
}
static void auth_ok(const string& ip) {
    std::lock_guard g(g_failmu);
    g_fail.erase(ip);
}

// Dò mật khẩu từ nhiều địa chỉ Internet cùng lúc: quá 20 lần sai trong 10 phút thì 10 phút không nhận mật khẩu
// từ Internet nữa (thiết bị đã có khoá và máy trong nhà vẫn vào được).
static std::deque<Clock::time_point> g_netfail;
static Clock::time_point g_netblock;
static bool net_login_blocked() {
    std::lock_guard g(g_failmu);
    return Clock::now() < g_netblock;
}
static void net_login_failed() {
    std::lock_guard g(g_failmu);
    auto now = Clock::now();
    g_netfail.push_back(now);
    while (now - g_netfail.front() > std::chrono::minutes(10)) g_netfail.pop_front();
    if (g_netfail.size() >= 20) {
        g_netblock = now + std::chrono::minutes(10);
        g_netfail.clear();
        logf("Có nơi đang dò mật khẩu từ Internet: tạm 10 phút không nhận mật khẩu từ Internet");
    }
}

// ======================= Tài khoản đăng nhập (PC là máy chủ) =======================
// Chủ PC tạo một tài khoản; iPhone/Safari đăng nhập bằng nó từ trong nhà hay từ Internet.
// Mật khẩu không lưu, chỉ lưu PBKDF2-HMAC-SHA256 600 000 vòng (mức OWASP khuyên) với muối ngẫu nhiên.
// remote_account.txt: tên, muối (chuỗi hex 32 ký tự, dùng nguyên chuỗi làm muối), số vòng, băm hex.
constexpr int ACC_ITER = 600000;
static std::mutex g_accmu;
static std::wstring g_accfile;  // remote_account.txt cạnh exe
static string g_acc_user, g_acc_salt, g_acc_hash;
static int g_acc_iter = 0;

static string pbkdf2_hex(const string& pass, const string& salt, int iter) {
    BCRYPT_ALG_HANDLE a;
    UCHAR out[32];
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG)) return "";
    NTSTATUS st = BCryptDeriveKeyPBKDF2(a, (PUCHAR)pass.data(), (ULONG)pass.size(), (PUCHAR)salt.data(), (ULONG)salt.size(),
                                        (ULONGLONG)iter, out, sizeof out, 0);
    BCryptCloseAlgorithmProvider(a, 0);
    return st ? "" : hexs(out, sizeof out);
}
static string trim(string u) {
    u.erase(0, u.find_first_not_of(" \t\r\n"));
    u.erase(u.find_last_not_of(" \t\r\n") + 1);
    return u;
}
static string acc_key(string u) {  // so tên không phân biệt hoa thường (chữ Latin)
    u = trim(u);
    for (auto& c : u) if (c >= 'A' && c <= 'Z') c += 32;
    return u;
}
static void load_account() {
    std::stringstream ss(read_file(g_accfile));
    string u, salt, it, h;
    std::getline(ss, u), std::getline(ss, salt), std::getline(ss, it), std::getline(ss, h);
    u = trim(u), salt = trim(salt), h = trim(h);
    bool ok = !u.empty() && salt.size() >= 16 && atoi(it.c_str()) > 0 && h.size() == 64;
    std::lock_guard g(g_accmu);
    g_acc_user = ok ? u : "", g_acc_salt = ok ? salt : "", g_acc_hash = ok ? h : "", g_acc_iter = ok ? atoi(it.c_str()) : 0;
}
static bool has_account() {
    std::lock_guard g(g_accmu);
    return !g_acc_hash.empty();
}
static string account_user() {
    std::lock_guard g(g_accmu);
    return g_acc_user;
}
// Tạo hoặc đổi tài khoản. Trả về lời báo lỗi, rỗng là được.
static string set_account(const string& user, const string& pass) {
    string u = trim(user);
    size_t chars = 0;
    for (unsigned char c : pass) chars += (c & 0xC0) != 0x80;  // đếm ký tự UTF-8, không đếm byte
    if (u.empty() || u.size() > 64) return "Tên đăng nhập cần từ 1 đến 64 ký tự.";
    if (chars < 8) return "Mật khẩu cần ít nhất 8 ký tự.";
    if (pass.size() > 1024) return "Mật khẩu quá dài.";
    uint8_t r[16];
    BCryptGenRandom(nullptr, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    string salt = hexs(r, sizeof r), h = pbkdf2_hex(pass, salt, ACC_ITER);
    if (h.empty()) return "Không băm được mật khẩu (BCrypt).";
    {
        std::ofstream f(std::filesystem::path(g_accfile), std::ios::binary | std::ios::trunc);
        f << u << "\n" << salt << "\n" << ACC_ITER << "\n" << h << "\n";
        if (!f) return "Không ghi được remote_account.txt.";
    }
    std::lock_guard g(g_accmu);
    g_acc_user = u, g_acc_salt = salt, g_acc_hash = h, g_acc_iter = ACC_ITER;
    return "";
}
static bool check_login(const string& user, const string& pass) {
    string u, salt, h;
    int it;
    {
        std::lock_guard g(g_accmu);
        u = g_acc_user, salt = g_acc_salt, h = g_acc_hash, it = g_acc_iter;
    }
    if (h.empty() || pass.size() > 1024) return false;
    string got = pbkdf2_hex(pass, salt, it);  // luôn băm, kể cả khi sai tên: thời gian trả lời không lộ tên đúng
    unsigned char d = acc_key(user) != acc_key(u) || got.size() != h.size();
    for (size_t i = 0; i < got.size() && i < h.size(); i++) d |= got[i] ^ h[i];
    return d == 0;
}

// ======================= Mở cổng trên router (UPnP IGD) =======================
// iPhone ở ngoài vào thẳng PC qua IP công khai của nhà, không qua máy chủ hay dịch vụ nào (giống Moonlight/Sunshine).
// Kênh đã mã hoá TLS (chứng chỉ được app ghim) và chỉ nhận khoá thiết bị đã ghép.
struct Igd {
    string host, control, service, local, ext_ip;
    int port = 0, ext_port = 0;
};
static std::mutex g_igdmu;
static Igd g_igd;  // cổng đang mở (ext_port = 0: chưa mở)
static string g_netstatus = "Tắt: chỉ vào được trong mạng nhà.";

static string lower(string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}
static bool split_url(const string& url, string& host, int& port, string& path) {
    if (url.compare(0, 7, "http://")) return false;
    size_t slash = url.find('/', 7);
    string hp = url.substr(7, slash == string::npos ? string::npos : slash - 7);
    path = slash == string::npos ? "/" : url.substr(slash);
    size_t c = hp.find(':');
    host = hp.substr(0, c);
    port = c == string::npos ? 80 : atoi(hp.c_str() + c + 1);
    return !host.empty() && port > 0;
}
static string xml_tag(const string& x, const string& tag, size_t from = 0) {
    size_t a = x.find("<" + tag + ">", from);
    if (a == string::npos) return "";
    a += tag.size() + 2;
    size_t b = x.find("</" + tag + ">", a);
    return b == string::npos ? "" : x.substr(a, b - a);
}
static bool http_req(const string& host, int port, const string& req, string& resp, string* local = nullptr) {
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) return false;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD to = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char*)&to, sizeof to);
    bool ok = !connect(s, (sockaddr*)&a, sizeof a) && send_all(s, req.data(), req.size());
    if (ok && local) {  // IP của PC phía router: dùng làm NewInternalClient
        sockaddr_in me{};
        int n = sizeof me;
        char b[32];
        if (!getsockname(s, (sockaddr*)&me, &n) && inet_ntop(AF_INET, &me.sin_addr, b, sizeof b)) *local = b;
    }
    resp.clear();
    char b[4096];
    for (int n; ok && (n = recv(s, b, sizeof b, 0)) > 0;) resp.append(b, n);
    closesocket(s);
    return ok && !resp.empty();
}
static bool igd_discover(Igd& u) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    DWORD to = 2500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    for (auto& ip : reachable_ips())
        if (!is_tailscale(ip)) {  // hỏi qua card mạng nhà, không qua VPN
            in_addr ifa;
            inet_pton(AF_INET, ip.c_str(), &ifa);
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (char*)&ifa, sizeof ifa);
            break;
        }
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &a.sin_addr);
    string q = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
               "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    sendto(s, q.data(), (int)q.size(), 0, (sockaddr*)&a, sizeof a);
    string loc;
    char b[2048];
    for (int i = 0; i < 10 && loc.empty(); i++) {
        int n = recvfrom(s, b, sizeof b, 0, nullptr, nullptr);
        if (n <= 0) break;
        string r(b, n), l = lower(r);
        size_t p = l.find("\r\nlocation:");
        if (p == string::npos) continue;
        p += 11;
        loc = r.substr(p, r.find("\r\n", p) - p);
        loc.erase(0, loc.find_first_not_of(' '));
    }
    closesocket(s);
    string path, desc;
    if (loc.empty() || !split_url(loc, u.host, u.port, path) ||
        !http_req(u.host, u.port, "GET " + path + " HTTP/1.1\r\nHost: " + u.host + ":" + std::to_string(u.port) +
                                      "\r\nConnection: close\r\n\r\n", desc, &u.local))
        return false;
    for (const char* svc : {"urn:schemas-upnp-org:service:WANIPConnection:2", "urn:schemas-upnp-org:service:WANIPConnection:1",
                            "urn:schemas-upnp-org:service:WANPPPConnection:1"}) {
        size_t p = desc.find(svc);
        string ctl = p == string::npos ? "" : xml_tag(desc, "controlURL", p), h, cp;
        if (ctl.empty()) continue;
        int pt;
        if (split_url(ctl, h, pt, cp)) ctl = cp;
        if (ctl[0] != '/') ctl = "/" + ctl;
        u.control = ctl, u.service = svc;
        return true;
    }
    return false;
}
static bool igd_call(const Igd& u, const string& action, const string& args, string& resp) {
    string body = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                  "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + " xmlns:u=\"" +
                  u.service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>";
    string req = "POST " + u.control + " HTTP/1.1\r\nHost: " + u.host + ":" + std::to_string(u.port) +
                 "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + u.service + "#" + action +
                 "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    return http_req(u.host, u.port, req, resp) && resp.compare(0, 12, "HTTP/1.1 200") == 0;
}
static bool igd_map(Igd& u) {
    string r;
    if (igd_call(u, "GetExternalIPAddress", "", r)) u.ext_ip = xml_tag(r, "NewExternalIPAddress");
    for (int port = g_port; port < g_port + 6; port++)
        for (int lease : {3600, 0}) {  // vài router chỉ nhận cổng vĩnh viễn (lỗi 725)
            string args = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
                          "</NewExternalPort><NewProtocol>TCP</NewProtocol><NewInternalPort>" + std::to_string(g_port) +
                          "</NewInternalPort><NewInternalClient>" + u.local + "</NewInternalClient><NewEnabled>1</NewEnabled>"
                          "<NewPortMappingDescription>Remote Desk</NewPortMappingDescription><NewLeaseDuration>" +
                          std::to_string(lease) + "</NewLeaseDuration>";
            if (igd_call(u, "AddPortMapping", args, r)) {
                u.ext_port = port;
                size_t pr = args.find("TCP");  // đường hình UDP dùng cùng số cổng; router không cho thì hình đi TCP
                igd_call(u, "AddPortMapping", args.replace(pr, 3, "UDP"), r);
                return true;
            }
            if (r.find("725") == string::npos) break;  // lỗi khác (vd. 718: cổng đã có máy khác dùng): thử cổng kế
        }
    return false;
}
static void igd_unmap(const Igd& u) {
    if (!u.ext_port) return;
    string r;
    for (const char* proto : {"TCP", "UDP"})
        igd_call(u, "DeletePortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(u.ext_port) +
                                             "</NewExternalPort><NewProtocol>" + proto + "</NewProtocol>", r);
}
static void set_netstatus(const string& m) {
    std::lock_guard g(g_igdmu);
    g_netstatus = m;
}
// IP công khai thật khi nhà có hai lớp router (UPnP chỉ thấy IP phía modem). Chỉ hỏi địa chỉ qua Cloudflare,
// không cần tài khoản; hình và điều khiển không đi qua đây.
static string https_get(const wchar_t* host, const std::wstring& path) {
    string body;
    HINTERNET ses = WinHttpOpen(L"RemoteDesk", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
    if (req) WinHttpSetTimeouts(req, 3000, 3000, 3000, 3000);
    if (req && WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        char b[1024];
        DWORD n;
        while (WinHttpReadData(req, b, sizeof b, &n) && n) body.append(b, n);
    }
    for (HINTERNET h : {req, con, ses}) if (h) WinHttpCloseHandle(h);
    return body;
}
static string public_ip() {
    string ip, body = https_get(L"1.1.1.1", L"/cdn-cgi/trace");
    size_t p = body.find("\nip=");
    if (p != string::npos) ip = body.substr(p + 4, body.find('\n', p + 4) - p - 4);
    return ip.find_first_not_of("0123456789.") == string::npos ? ip : "";  // chỉ nhận IPv4
}
static SOCKET tcp_connect(const string& host, int port, int ms) {
    addrinfo hints{}, *ai = nullptr;
    hints.ai_family = AF_INET, hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &ai) || !ai) return INVALID_SOCKET;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, ai->ai_addr, (int)ai->ai_addrlen);
    freeaddrinfo(ai);
    fd_set w, e;
    FD_ZERO(&w);  // FD_* là macro do{...}while(0): không nối bằng dấu phẩy được
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    timeval tv{ms / 1000, ms % 1000 * 1000};
    if (select(0, nullptr, &w, &e, &tv) != 1 || !FD_ISSET(s, &w)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nd, sizeof nd);
    return s;
}

// Thử nối TCP (chờ tối đa 3 giây). Từ PC nối vào IP công khai của chính nhà mình chỉ thông khi modem đã chuyển cổng
// và hỗ trợ NAT vòng (hairpin): thông là chắc chắn mở, không thông thì chưa chắc.
static bool port_open(const string& ip, int port) {
    SOCKET s = tcp_connect(ip, port, 3000);
    if (s == INVALID_SOCKET) return false;
    closesocket(s);
    return true;
}
// Tên miền riêng (DDNS): iPhone ở xa vào bằng tên cố định kể cả khi nhà đổi IP, không cần quét mã QR.
// Tên *.duckdns.org có token thì PC tự báo IP mới cho DuckDNS (miễn phí; chỉ là DNS, hình và điều khiển vẫn đi thẳng).
// Tên khác thì coi như modem/router tự cập nhật DDNS, PC chỉ gửi tên cho iPhone.
static std::mutex g_ddnsmu;
static string g_ddns, g_ddns_token, g_ddns_ip;  // g_ddns_ip: IP đã báo DuckDNS lần cuối
static std::atomic<bool> g_net_kick{false};    // đổi tên miền: kiểm tra mạng ngay, không chờ hết 20 phút
static string url_enc(const string& s);
static std::wstring wide(const string& s);
static string ddns_name() {
    std::lock_guard g(g_ddnsmu);
    return g_ddns;
}
// "nha" -> "nha.duckdns.org". Chỉ nhận chữ không dấu, số, dấu chấm, gạch ngang; sai trả "".
static string ddns_norm(string h) {
    h = trim(h);
    std::transform(h.begin(), h.end(), h.begin(), ::tolower);
    if (h.empty() || h.size() > 253 || h.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != string::npos ||
        h.front() == '.' || h.back() == '.' || h.front() == '-' || h.find("..") != string::npos)
        return "";
    return h.find('.') == string::npos ? h + ".duckdns.org" : h;
}
static void ddns_update() {
    string host, tok, last;
    {
        std::lock_guard g(g_ddnsmu);
        host = g_ddns, tok = g_ddns_token, last = g_ddns_ip;
    }
    const string suf = ".duckdns.org";
    if (tok.empty() || !host.ends_with(suf)) return;
    string ip = public_ip();
    if (ip.empty() || ip == last) return;
    string r = https_get(L"www.duckdns.org", wide("/update?domains=" + url_enc(host.substr(0, host.size() - suf.size())) +
                                                  "&token=" + url_enc(tok) + "&ip=" + ip));
    if (r.starts_with("OK")) {
        std::lock_guard g(g_ddnsmu);
        g_ddns_ip = ip;
    }
    if (r.starts_with("OK")) logf("Tên miền %s đã trỏ về %s", host.c_str(), ip.c_str());
    else logf("DuckDNS không nhận cập nhật cho %s (trả \"%s\"): kiểm tra tên và token", host.c_str(), r.substr(0, 16).c_str());
}
// Luồng nền: bật "Từ Internet" thì mở cổng trên router và gia hạn mỗi 20 phút; tắt thì đóng cổng.
static void remote_loop() {
    auto next = Clock::now();
    bool was = false, told = false;
    string lan;
    for (auto& ip : reachable_ips()) if (lan.empty() && !is_tailscale(ip)) lan = ip;
    const string port = std::to_string(g_port);
    for (;; Sleep(1000)) {
        bool on = g_remote;
        if (!on && was) {
            Igd u;
            {
                std::lock_guard g(g_igdmu);
                u = g_igd;
                g_igd = Igd{};
                g_netstatus = "Tắt: chỉ vào được trong mạng nhà.";
            }
            igd_unmap(u);
            logf("Đã đóng cổng trên router");
            was = false;
        }
        if (!on || (was && Clock::now() < next && !g_net_kick.exchange(false))) continue;
        was = true;
        next = Clock::now() + std::chrono::minutes(1);  // lỗi thì một phút sau thử lại
        ddns_update();  // trước cả UPnP: router không có UPnP vẫn chuyển cổng tay được
        Igd u;
        if (!igd_discover(u)) { set_netstatus("Router không bật UPnP: tự chuyển cổng TCP và UDP " + port + " về " + lan + " trên router."); continue; }
        if (!igd_map(u)) { set_netstatus("Router từ chối mở cổng " + port + " (UPnP)."); continue; }
        string wan = u.ext_ip;  // IP phía Internet của router này
        bool two = wan.empty() || is_private(wan);
        string pub = two ? public_ip() : wan;
        if (pub.empty()) { set_netstatus("Đã mở cổng trên router nhưng không biết IP công khai của nhà."); continue; }
        bool reach = port_open(pub, u.ext_port);
        if (two && !told) {
            string modem = wan.substr(0, wan.rfind('.') + 1) + "1";
            logf("Nhà có 2 lớp router: modem nhà mạng (thường là %s) → router %s → PC. Đã tự mở cổng trên router trong. "
                 "Còn một việc làm tay một lần: vào trang quản trị modem, chuyển cổng TCP và UDP %d về %s:%d (hoặc đặt DMZ = %s).",
                 modem.c_str(), wan.c_str(), u.ext_port, wan.c_str(), u.ext_port, wan.c_str());
            told = true;
        }
        bool fresh;
        {
            std::lock_guard g(g_igdmu);
            fresh = g_igd.ext_ip != pub || g_igd.ext_port != u.ext_port;
            g_igd = u;
            g_igd.ext_ip = pub;  // địa chỉ iPhone dùng từ ngoài
            g_netstatus = reach ? "Đang mở: " + pub + ":" + std::to_string(u.ext_port) + " (đã thử thông)"
                          : two ? "Cần chuyển cổng " + std::to_string(u.ext_port) + " trên modem nhà mạng (xem nhật ký)"
                                : "Đang mở: " + pub + ":" + std::to_string(u.ext_port) + " (chưa thử được từ PC, hãy thử bằng 4G)";
        }
        if (fresh) logf("Cổng từ Internet: %s:%d%s", pub.c_str(), u.ext_port, reach ? " (đã thử thông)" : "");
        next = Clock::now() + std::chrono::minutes(reach ? 20 : 2);  // chưa thông thì 2 phút kiểm lại (chờ bạn sửa modem)
    }
}
// Địa chỉ gửi cho app: LAN, Tailscale, tên miền riêng, rồi IP công khai nếu đã mở cổng.
static std::vector<string> client_addrs() {
    std::vector<string> v;
    for (auto& ip : reachable_ips()) v.push_back(ip + ":" + std::to_string(g_port));
    string dn = ddns_name();
    std::lock_guard g(g_igdmu);
    if (g_remote && !dn.empty()) v.push_back(dn + ":" + std::to_string(g_igd.ext_port ? g_igd.ext_port : g_port));
    if (g_igd.ext_port) v.push_back(g_igd.ext_ip + ":" + std::to_string(g_igd.ext_port));
    return v;
}

static string url_enc(const string& s) {  // khai báo trước ở phần tên miền
    string o;
    char b[4];
    for (unsigned char c : s) {
        if (isalnum(c) || strchr("-._~:,", c)) o += (char)c;
        else snprintf(b, sizeof b, "%%%02X", c), o += b;
    }
    return o;
}
// remotedesk://pair?n=tên máy&a=ip[:cổng],...&c=mã dùng một lần&f=SHA-256 chứng chỉ. Cổng 8443 thì bỏ cho mã QR nhỏ hơn.
static string pair_url(const string& code) {
    string a, name;
    for (auto ip : client_addrs()) {
        if (ip.ends_with(":8443")) ip.resize(ip.size() - 5);
        a += (a.empty() ? "" : ",") + ip;
    }
    name = pc_name();
    string f = g_cert ? sha256_hex(string((const char*)g_cert->pbCertEncoded, g_cert->cbCertEncoded)) : "";
    return "remotedesk://pair?n=" + url_enc(name) + "&a=" + url_enc(a) + "&c=" + code + (f.empty() ? "" : "&f=" + f);
}

// File PC mời iPhone tải (nút "Gửi tới iPhone" hoặc kéo thả vào cửa sổ). Mã ngẫu nhiên, hết hạn sau 1 giờ;
// không xoá sau khi tải để iPhone mất mạng giữa chừng còn tải lại được.
struct Offer {
    std::wstring path;
    string name;
    uint64_t size = 0;
    ULONGLONG until = 0;
};
static std::mutex g_offmu;
static std::map<string, Offer> g_offers;
static bool find_offer(const string& id, Offer& o) {
    std::lock_guard g(g_offmu);
    auto it = g_offers.find(id);
    if (it == g_offers.end() || GetTickCount64() > it->second.until) return false;
    o = it->second;
    return true;
}
// Thư mục nhận file từ iPhone: Tải về\Remote Desk.
static std::filesystem::path recv_dir() {
    PWSTR p = nullptr;
    std::filesystem::path d = !g_test && SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p)) ? std::filesystem::path(p) / L"Remote Desk"
                                                                                              : std::filesystem::path(g_dir) / L"File nhận được";
    CoTaskMemFree(p);
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return d;
}
static std::filesystem::path unique_path(const std::filesystem::path& dir, const string& name) {
    std::filesystem::path f = dir / wide(name), stem = f.stem(), ext = f.extension();
    for (int i = 1; std::filesystem::exists(f); i++) f = dir / (stem.wstring() + L" (" + std::to_wstring(i) + L")" + ext.wstring());
    return f;
}

// Đọc len byte thân HTTP vào thư mục nhận (ghi .part rồi đổi tên). Trả đường dẫn; rỗng: đứt giữa chừng hoặc đĩa đầy, đã xoá phần dở.
static std::filesystem::path recv_file(Tls& t, uint64_t len, const string& name, const std::function<void(uint64_t)>& progress = {}) {
    auto dst = unique_path(recv_dir(), safe_name(name)), part = dst;
    part += L".part";
    uint64_t got = 0;
    bool ok;
    {
        std::ofstream f(part, std::ios::binary);
        while (f && got < len) {
            if (t.plain.empty() && !t.fill()) break;
            size_t k = (size_t)std::min<uint64_t>(t.plain.size(), len - got);
            f.write(t.plain.data(), k);
            got += k;
            t.plain.erase(0, k);
            if (progress) progress(got);
        }
        f.close();
        ok = f && got == len;
    }
    std::error_code ec;
    if (ok) std::filesystem::rename(part, dst, ec);
    if (ok && !ec) return dst;
    std::filesystem::remove(part, ec);
    return {};
}

// ======================= Phiên điều khiển =======================
// ======================= Đường hình UDP: mã hoá AES-256-GCM từng gói, mã sửa lỗi Reed-Solomon =======================
// Qua TCP (WebSocket + TLS), mất một gói là cả luồng phải chờ gửi lại: 4G chập chờn thì hình giật. Đường UDP chia mỗi khung
// thành gói ~1,2 KB kèm 20% gói dư (Reed-Solomon): mất vài gói vẫn dựng lại được khung, không phải chờ.
// Bảo mật (Moonlight/Sunshine mã hoá hình bằng AES-GCM, Parsec dùng DTLS):
//  - Mỗi phiên một khoá AES-256 và mã phiên ngẫu nhiên, gửi cho iPhone bên trong TLS (chứng chỉ PC đã được ghim).
//  - Mỗi gói mã hoá và xác thực bằng AES-GCM. Nonce = hướng (4 byte) + số thứ tự gói (8 byte) như RFC 5116, không bao
//    giờ lặp. Phần đầu gói (loại, mã phiên, số thứ tự) không mã hoá nhưng được xác thực (AAD).
//  - Cửa sổ chống phát lại 64 gói (như IPsec). Gói hỏng, sai khoá, phát lại đều bị bỏ.
//  - Chống bị lợi dụng làm khuếch đại (như QUIC): PC chỉ gửi hình tới địa chỉ vừa chứng minh có khoá VÀ trả đúng thử thách
//    ngẫu nhiên PC gửi tới chính địa chỉ đó. Trước đó chỉ trả một gói ACK nhỏ hơn gói nhận được.
//  - Mỗi khoá tối đa 2^27 gói (giới hạn an toàn của AES-GCM với gói ≤ 2 KB là 2^28, RFC 9001), quá thì quay về TCP.
// Gói: [loại 1][0 1][mã phiên 4][số thứ tự 8] | bản mã | nhãn xác thực 16.
namespace udp {
enum : uint8_t { HELLO = 1, ACK = 2, VIDEO = 3, FEEDBACK = 4 };
constexpr int HDR = 14, TAG = 16, VHDR = 14, SHARD = 1200, KMAX = 200, FEC = 20;  // FEC: % gói dư mỗi khối
constexpr uint32_t DOWN = 1, UP = 2;  // hướng trong nonce: PC→iPhone, iPhone→PC
constexpr uint64_t MAXSEQ = 1ull << 27;
}  // namespace udp
static SOCKET g_udp = INVALID_SOCKET;

static void put_be(uint8_t* p, uint64_t v, int n) { for (int i = n - 1; i >= 0; i--) p[i] = (uint8_t)v, v >>= 8; }
static uint64_t get_be(const uint8_t* p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = v << 8 | p[i];
    return v;
}
static string b64(const uint8_t* p, size_t n) {
    DWORD m = 0;
    CryptBinaryToStringA(p, (DWORD)n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &m);
    string o(m, '\0');
    CryptBinaryToStringA(p, (DWORD)n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, o.data(), &m);
    o.resize(m);
    return o;
}

// AES-256-GCM bằng BCrypt (AES-NI). Mỗi luồng một đối tượng: một khoá BCrypt không dùng chung giữa các luồng.
struct Gcm {
    BCRYPT_KEY_HANDLE k = nullptr;
    explicit Gcm(const uint8_t key[32]) {
        static BCRYPT_ALG_HANDLE alg = [] {
            BCRYPT_ALG_HANDLE a = nullptr;
            BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, nullptr, 0);
            BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof BCRYPT_CHAIN_MODE_GCM, 0);
            return a;
        }();
        BCryptGenerateSymmetricKey(alg, &k, nullptr, 0, (PUCHAR)key, 32, 0);
    }
    ~Gcm() { if (k) BCryptDestroyKey(k); }
    bool run(bool enc, const uint8_t* nonce, const uint8_t* aad, ULONG na, const uint8_t* in, ULONG n, uint8_t* out, uint8_t* tag) {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
        BCRYPT_INIT_AUTH_MODE_INFO(ai);
        ai.pbNonce = (PUCHAR)nonce, ai.cbNonce = 12, ai.pbAuthData = (PUCHAR)aad, ai.cbAuthData = na;
        ai.pbTag = tag, ai.cbTag = udp::TAG;
        ULONG got = 0;
        return (enc ? BCryptEncrypt(k, (PUCHAR)in, n, &ai, nullptr, 0, out, n, &got, 0)
                    : BCryptDecrypt(k, (PUCHAR)in, n, &ai, nullptr, 0, out, n, &got, 0)) == 0 && got == n;
    }
};
static void nonce_of(uint8_t n[12], uint32_t dir, uint64_t seq) { put_be(n, dir, 4), put_be(n + 4, seq, 8); }
static string seal_packet(Gcm& g, uint8_t type, uint32_t sid, uint64_t seq, uint32_t dir, const uint8_t* body, size_t n) {
    string p(udp::HDR + n + udp::TAG, '\0');
    uint8_t* b = (uint8_t*)p.data();
    b[0] = type;
    put_be(b + 2, sid, 4), put_be(b + 6, seq, 8);
    uint8_t nonce[12];
    nonce_of(nonce, dir, seq);
    return g.run(true, nonce, b, udp::HDR, body, (ULONG)n, b + udp::HDR, b + udp::HDR + n) ? p : string();
}
static bool open_packet(Gcm& g, uint32_t dir, const uint8_t* p, size_t n, std::vector<uint8_t>& body) {
    if (n <= (size_t)(udp::HDR + udp::TAG)) return false;
    body.resize(n - udp::HDR - udp::TAG);
    uint8_t nonce[12];
    nonce_of(nonce, dir, get_be(p + 6, 8));
    return g.run(false, nonce, p, udp::HDR, p + udp::HDR, (ULONG)body.size(), body.data(), const_cast<uint8_t*>(p + n - udp::TAG));
}

// Cửa sổ chống phát lại 64 gói như IPsec: gói đã nhận hoặc cũ hơn cửa sổ thì bỏ. Chỉ ghi nhận gói đã xác thực.
struct Replay {
    uint64_t top = 0, bits = 0;
    bool check(uint64_t s) const { return s && (s > top || (top - s < 64 && !(bits >> (top - s) & 1))); }
    void accept(uint64_t s) {
        if (s > top) bits = s - top >= 64 ? 1 : bits << (s - top) | 1, top = s;
        else bits |= 1ull << (top - s);
    }
};

// GF(256), đa thức 0x11D. Mã Cauchy hệ thống: mảnh dư i = Σ_j c(i,j)·mảnh dữ liệu j, c(i,j) = 1/((K+i) XOR j).
// Mọi ma trận con vuông của ma trận Cauchy khả nghịch, nên nhận đủ K mảnh bất kỳ trong K+M là dựng lại được khung.
struct Gf {
    uint8_t mul[256][256], inv[256];
    Gf() {
        uint8_t ex[512], lg[256]{};
        for (int i = 0, x = 1; i < 255; i++) {
            ex[i] = ex[i + 255] = (uint8_t)x, lg[x] = (uint8_t)i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int a = 0; a < 256; a++)
            for (int b = 0; b < 256; b++) mul[a][b] = a && b ? ex[lg[a] + lg[b]] : 0;
        inv[0] = 0;
        for (int a = 1; a < 256; a++) inv[a] = ex[255 - lg[a]];
    }
};
static const Gf& gf() {
    static Gf g;
    return g;
}
static void rs_parity(const std::vector<const uint8_t*>& data, int k, int m, size_t len, std::vector<std::vector<uint8_t>>& par) {
    const Gf& g = gf();
    par.assign(m, std::vector<uint8_t>(len, 0));
    for (int i = 0; i < m; i++)
        for (int j = 0; j < k; j++) {
            const uint8_t* row = g.mul[g.inv[(uint8_t)((k + i) ^ j)]];
            const uint8_t* d = data[j];
            uint8_t* o = par[i].data();
            for (size_t t = 0; t < len; t++) o[t] ^= row[d[t]];
        }
}
// Một khung (byte cờ + dữ liệu, giống gói WebSocket) thành các mảnh. Mảnh: [số khung 4][độ dài khung 4][khối][số khối]
// [chỉ số mảnh][K][M][0] rồi SHARD byte. Khung lớn (khung khoá) chia khối ≤ KMAX mảnh dữ liệu (K+M ≤ 255).
static void udp_shards(uint32_t frame, const string& msg, std::vector<std::vector<uint8_t>>& out) {
    out.clear();
    size_t per = (size_t)udp::KMAX * udp::SHARD, blocks = (msg.size() + per - 1) / per;
    for (size_t b = 0; b < blocks; b++) {
        size_t off = b * per, len = std::min(per, msg.size() - off);
        int k = (int)((len + udp::SHARD - 1) / udp::SHARD), m = std::max(1, (k * udp::FEC + 99) / 100);
        std::vector<std::vector<uint8_t>> data(k, std::vector<uint8_t>(udp::SHARD, 0));
        std::vector<const uint8_t*> ptr;
        for (int j = 0; j < k; j++) {
            memcpy(data[j].data(), msg.data() + off + (size_t)j * udp::SHARD, std::min<size_t>(udp::SHARD, len - (size_t)j * udp::SHARD));
            ptr.push_back(data[j].data());
        }
        std::vector<std::vector<uint8_t>> par;
        rs_parity(ptr, k, m, udp::SHARD, par);
        for (int i = 0; i < k + m; i++) {
            std::vector<uint8_t> v(udp::VHDR + udp::SHARD);
            put_be(&v[0], frame, 4), put_be(&v[4], msg.size(), 4);
            v[8] = (uint8_t)b, v[9] = (uint8_t)blocks, v[10] = (uint8_t)i, v[11] = (uint8_t)k, v[12] = (uint8_t)m;
            memcpy(&v[udp::VHDR], i < k ? data[i].data() : par[i - k].data(), udp::SHARD);
            out.push_back(std::move(v));
        }
    }
}
static bool same_addr(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}
// Dựng lại các mảnh dữ liệu còn thiếu (rỗng) trong sh[0, k) từ mảnh dư sh[k, k+m): thiếu e mảnh thì chỉ phải khử Gauss hệ e×e.
// Trả số mảnh đã dựng, -1 nếu thiếu nhiều hơn số mảnh dư đang có.
static int rs_recover(std::vector<std::vector<uint8_t>>& sh, int k, int m) {
    const Gf& g = gf();
    std::vector<int> miss, par;
    for (int j = 0; j < k; j++) if (sh[j].empty()) miss.push_back(j);
    for (int i = k; i < k + m && par.size() < miss.size(); i++) if (!sh[i].empty()) par.push_back(i);
    int e = (int)miss.size();
    if ((int)par.size() < e) return -1;
    auto coef = [&](int i, int j) { return g.inv[(uint8_t)(i ^ j)]; };
    auto add = [&](std::vector<uint8_t>& o, const std::vector<uint8_t>& d, uint8_t c) {
        for (size_t t = 0; t < o.size(); t++) o[t] ^= g.mul[c][d[t]];
    };
    std::vector<std::vector<uint8_t>> a(e), y(e);  // a·(mảnh thiếu) = y, với y = mảnh dư trừ phần của các mảnh đang có
    for (int r = 0; r < e; r++) {
        y[r] = sh[par[r]];
        for (int j = 0; j < k; j++) if (!sh[j].empty()) add(y[r], sh[j], coef(par[r], j));
        for (int j : miss) a[r].push_back(coef(par[r], j));
    }
    for (int c = 0; c < e; c++) {
        int p = c;
        while (p < e && !a[p][c]) p++;
        if (p == e) return -1;
        std::swap(a[p], a[c]), std::swap(y[p], y[c]);
        uint8_t f = g.inv[a[c][c]];
        for (auto& x : a[c]) x = g.mul[f][x];
        for (auto& x : y[c]) x = g.mul[f][x];
        for (int r = 0; r < e; r++)
            if (uint8_t q = a[r][c]; r != c && q) add(a[r], a[c], q), add(y[r], y[c], q);
    }
    for (int r = 0; r < e; r++) sh[miss[r]] = std::move(y[r]);
    return e;
}

// Phía xem (cửa sổ Điều khiển PC khác; app iPhone có bản Swift trong UDPVideo.swift): dựng khung từ các mảnh, giao đúng thứ tự. Khung
// không dựng được thì bỏ, xin khung khoá, và bỏ luôn các khung sau cho tới khung khoá để không hiện hình vỡ.
struct FrameAssembler {
    struct Block { int k = 0, m = 0, got = 0; bool done = false; std::vector<std::vector<uint8_t>> sh; };
    struct Frame { size_t len = 0; int done = 0; std::vector<Block> b; string whole; };
    std::map<uint32_t, Frame> frames;
    uint32_t next = 0, newest = 0, gap = 0, last = 0, received = 0, fixed = 0, lost = 0;  // next: khung kế phải giao; last: khung vừa giao
    ULONGLONG gap_at = 0, asked = 0;
    bool started = false, wait_key = true;
    std::function<void(const string&)> deliver;
    std::function<void()> need_key;

    void add(const std::vector<uint8_t>& p, ULONGLONG now) {
        if (p.size() != udp::VHDR + udp::SHARD) return;
        received++;
        uint32_t f = (uint32_t)get_be(&p[0], 4);
        size_t len = (size_t)get_be(&p[4], 4), per = (size_t)udp::KMAX * udp::SHARD, off = p[8] * per;
        int bi = p[8], nb = p[9], i = p[10], k = p[11], m = p[12];
        if (bi >= nb || len <= off || len > nb * per || i >= k + m || k + m > 255) return;
        size_t part = std::min(per, len - off);
        if (k != (int)((part + udp::SHARD - 1) / udp::SHARD)) return;
        if (!started) started = true, next = newest = f, asked = now;
        if (f < next || f - next > 10000) return;  // khung đã giao hoặc đã bỏ; số khung vô lý thì flush lặp mãi
        Frame& fr = frames[f];
        if (fr.b.empty()) fr.len = len, fr.b.resize(nb);
        if (fr.len != len || (int)fr.b.size() != nb || fr.b[bi].done) return;
        Block& b = fr.b[bi];
        if (b.sh.empty()) b.k = k, b.m = m, b.sh.resize(k + m);
        if (b.m != m || !b.sh[i].empty()) return;
        b.sh[i].assign(p.begin() + udp::VHDR, p.end());
        if (++b.got >= k) {
            fixed += rs_recover(b.sh, k, m);
            fr.whole.resize(len);
            for (int j = 0; j < k; j++) memcpy(&fr.whole[off + (size_t)j * udp::SHARD], b.sh[j].data(), std::min<size_t>(udp::SHARD, part - (size_t)j * udp::SHARD));
            b.sh.clear(), b.done = true, fr.done++;
        }
        newest = std::max(newest, f);
        flush(now);
    }
    void flush(ULONGLONG now) {
        while (started && next <= newest) {
            auto it = frames.find(next);
            if (it != frames.end() && it->second.done == (int)it->second.b.size()) {
                string whole = std::move(it->second.whole);
                frames.erase(it);
                last = next++;
                if (wait_key && !(whole[0] & 1)) continue;  // chưa tới khung khoá
                wait_key = false;
                deliver(whole);
                continue;
            }
            if (next == newest) return;  // khung mới nhất: còn đang tới
            if (gap != next) gap = next, gap_at = now;
            if (newest - next <= 3 && now - gap_at <= 80) return;  // chờ gói tới trễ; quá 3 khung hoặc 80 ms thì coi như mất
            frames.erase(next++), lost++;
            if (!wait_key) wait_key = true, asked = now, need_key();
        }
    }
    void tick(ULONGLONG now) {
        flush(now);
        if (started && wait_key && now - asked > 500) asked = now, need_key();  // xin rồi mà khung khoá chưa tới
    }
};
struct UdpVideo {
    SOCKET s;
    Gcm g;
    uint32_t sid;
    uint64_t seq = 0, challenge = 0;
    Replay seen_seq;
    FrameAssembler as;
    std::atomic<bool> stop{false};
    std::atomic<ULONGLONG> seen{0};  // lúc nhận gói hình gần nhất
    std::thread th;
    // frame, need_key chạy trên luồng nhận. Gửi tới đúng máy và cổng mà kết nối TCP đang dùng.
    UdpVideo(SOCKET tcp, const uint8_t key[32], uint32_t id, std::function<void(const string&)> frame, std::function<void()> need_key) : g(key), sid(id) {
        as.deliver = std::move(frame), as.need_key = std::move(need_key);
        sockaddr_in a{};
        int n = sizeof a, rb = 4 << 20;  // đủ chứa vài khung khoá trong lúc đang giải mã
        u_long nb = 1;
        getpeername(tcp, (sockaddr*)&a, &n);
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char*)&rb, sizeof rb);
        ioctlsocket(s, FIONBIO, &nb);
        connect(s, (sockaddr*)&a, sizeof a);  // chỉ nhận gói từ PC đó
        th = std::thread([this] { run(); });
    }
    ~UdpVideo() { stop = true, th.join(), closesocket(s); }
    void report(bool hello) {  // chào, hoặc báo số liệu kèm thử thách của PC; cũng giữ cổng NAT mở
        uint8_t b[24];
        put_be(b, challenge, 8), put_be(b + 8, as.received, 4), put_be(b + 12, as.fixed, 4), put_be(b + 16, as.lost, 4), put_be(b + 20, as.last, 4);
        string p = seal_packet(g, hello ? udp::HELLO : udp::FEEDBACK, sid, ++seq, udp::UP, b, sizeof b);
        ::send(s, p.data(), (int)p.size(), 0);
    }
    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // khung được giải mã ngay trên luồng này
        std::vector<uint8_t> body;
        uint8_t p[2048];
        for (ULONGLONG next = 0; !stop;) {
            ULONGLONG now = GetTickCount64();
            if (now >= next) {
                bool flowing = now - seen < 1000;
                report(!challenge && !flowing);
                as.tick(now);
                next = now + (flowing ? 100 : 250);
            }
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(s, &rd);
            timeval tv{0, 50000};
            if (select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
            int n = recv(s, (char*)p, sizeof p, 0);
            if (n < udp::HDR + udp::TAG || (uint32_t)get_be(p + 2, 4) != sid) continue;  // gói lạ, hoặc ICMP "cổng đóng": bỏ
            uint64_t q = get_be(p + 6, 8);
            if (!seen_seq.check(q) || !open_packet(g, udp::DOWN, p, n, body)) continue;
            seen_seq.accept(q);
            if (p[0] == udp::ACK && body.size() >= 8) challenge = get_be(body.data(), 8), report(false);  // trả thử thách: hình chuyển sang UDP
            else if (p[0] == udp::VIDEO) seen = GetTickCount64(), as.add(body, seen);
        }
        CoUninitialize();
    }
};

// ======================= Tay cầm ảo (ViGEmBus) =======================
// TV gửi trạng thái tay cầm {"t":"pad","b":nút XInput,"lt","rt":0..255,"lx","ly","rx","ry":-32768..32767}. PC cắm một tay cầm
// Xbox 360 ảo qua driver ViGEmBus (người dùng tự cài, có chữ ký) bằng IOCTL trực tiếp; cấu trúc theo
// ViGEmClient include/ViGEm/km/BusShared.h. Game nào nhận tay cầm Xbox (XInput) là nhận tay cầm của TV.
namespace vigem {
const GUID BUS = {0x96E42B22, 0xF5E9, 0x42F8, {0xB0, 0x43, 0xED, 0x0F, 0x93, 0x2F, 0x01, 0x4F}};
constexpr DWORD io(int i) { return CTL_CODE(FILE_DEVICE_BUS_EXTENDER, 0x801 + i, METHOD_BUFFERED, FILE_WRITE_DATA); }
constexpr DWORD PLUGIN = io(0), UNPLUG = io(1), CHECK_VERSION = io(2), WAIT_READY = io(3), XUSB_SUBMIT = io(0x201);
struct Report { USHORT buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct Submit { ULONG size, serial; Report r; };
struct Plugin { ULONG size, serial; INT type; USHORT vid, pid; };
struct Serial { ULONG size, serial; };  // UNPLUG, WAIT_DEVICE_READY; CHECK_VERSION cùng dạng (size, version)
static_assert(sizeof(Report) == 12 && sizeof(Submit) == 20 && sizeof(Plugin) == 16);
}  // namespace vigem
static bool pad_report(const string& m, vigem::Report& r) {
    double b, v;
    if (!jnum(m, "b", b)) return false;
    auto ax = [&](const char* k) { return jnum(m, k, v) ? (SHORT)std::clamp(v, -32768.0, 32767.0) : (SHORT)0; };
    auto tr = [&](const char* k) { return jnum(m, k, v) ? (BYTE)std::clamp(v, 0.0, 255.0) : (BYTE)0; };
    r = {(USHORT)std::clamp(b, 0.0, 65535.0), tr("lt"), tr("rt"), ax("lx"), ax("ly"), ax("rx"), ax("ry")};
    return true;
}
static bool pad_read(DWORD i, vigem::Report& r) {  // tay cầm XInput thứ i cắm vào máy này (cửa sổ Điều khiển PC khác gửi sang PC kia)
    static_assert(sizeof(XINPUT_GAMEPAD) == sizeof r);
    static auto get = (DWORD(WINAPI*)(DWORD, XINPUT_STATE*))(void*)GetProcAddress(LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "XInputGetState");
    XINPUT_STATE s{};
    if (g_test) {  // chạy thử: không đọc tay cầm thật
        string b = read_file(g_dir + L"\\pad.bin");
        if (i || b.size() != sizeof r) return false;
        memcpy(&s.Gamepad, b.data(), sizeof r);
    } else if (!get || get(i, &s)) return false;
    memcpy(&r, &s.Gamepad, sizeof r);
    return true;
}
static string pad_msg(const vigem::Report& r) {
    char b[160];
    snprintf(b, sizeof b, R"({"t":"pad","b":%d,"lt":%d,"rt":%d,"lx":%d,"ly":%d,"rx":%d,"ry":%d})", r.buttons, r.lt, r.rt, r.lx, r.ly, r.rx, r.ry);
    return b;
}
struct Gamepad {
    HANDLE h = INVALID_HANDLE_VALUE;
    ULONG serial = 0;
    bool failed = false;  // không có ViGEmBus: chỉ thử một lần mỗi phiên
    bool io(DWORD code, void* in, DWORD n) {
        DWORD got;
        return DeviceIoControl(h, code, in, n, nullptr, 0, &got, nullptr);
    }
    bool plug() {
        HDEVINFO di = SetupDiGetClassDevsW(&vigem::BUS, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (di == INVALID_HANDLE_VALUE) return false;
        SP_DEVICE_INTERFACE_DATA id{sizeof id};
        for (DWORD i = 0; h == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(di, nullptr, &vigem::BUS, i, &id); i++) {
            DWORD need = 0;
            SetupDiGetDeviceInterfaceDetailW(di, &id, nullptr, 0, &need, nullptr);
            std::vector<BYTE> buf(std::max<DWORD>(need, sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)));
            auto d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
            d->cbSize = sizeof *d;
            if (!SetupDiGetDeviceInterfaceDetailW(di, &id, d, (DWORD)buf.size(), nullptr, nullptr)) continue;
            h = CreateFileW(d->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            vigem::Serial ver{sizeof ver, 1};  // VIGEM_COMMON_VERSION
            if (h != INVALID_HANDLE_VALUE && !io(vigem::CHECK_VERSION, &ver, sizeof ver)) CloseHandle(h), h = INVALID_HANDLE_VALUE;
        }
        SetupDiDestroyDeviceInfoList(di);
        if (h == INVALID_HANDLE_VALUE) return false;
        for (ULONG s = 1; s <= 16 && !serial; s++) {  // chỗ trống đầu tiên trên bus
            vigem::Plugin p{sizeof p, s, 0 /* Xbox 360 có dây */, 0, 0};
            if (!io(vigem::PLUGIN, &p, sizeof p)) continue;
            serial = s;
            vigem::Serial w{sizeof w, s};
            io(vigem::WAIT_READY, &w, sizeof w);  // bus cũ (< 1.17) không có lệnh này: bỏ qua lỗi
        }
        if (!serial) CloseHandle(h), h = INVALID_HANDLE_VALUE;
        return serial != 0;
    }
    bool send(const vigem::Report& r) {
        bool fresh = !serial;
        if (!serial && (failed || !plug())) return failed = true, false;
        vigem::Submit x{sizeof x, serial, r};
        for (int i = 0; i < (fresh ? 20 : 1); i++) {  // vừa cắm: bus cần chút thời gian mới nhận báo cáo đầu (đo được lỗi 259)
            if (io(vigem::XUSB_SUBMIT, &x, sizeof x)) return true;
            Sleep(25);
        }
        return false;
    }
    ~Gamepad() {  // đóng handle thì bus cũng tự rút, rút trước cho game thấy ngay
        if (serial) {
            vigem::Serial u{sizeof u, serial};
            io(vigem::UNPLUG, &u, sizeof u);
        }
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

// ======================= Thư viện game (màn chọn game kiểu Steam trên TV) =======================
// Game Steam (appmanifest_*.acf ở mọi thư viện, ảnh bìa trong appcache\librarycache) và Epic (Manifests\*.item thuộc mục games).
// ======================= Hình nền =======================
// Trên mọi thiết bị, mỗi PC là một màn hình mang đúng hình nền của nó: nhìn là biết máy nào. PC chỉ đưa hình nền đã thu nhỏ, và chỉ
// cho thiết bị đã đăng nhập (GET /art?id=wall, cùng khoá với file); không lộ thứ gì đang mở trên màn hình.
using Pic = std::shared_ptr<Gdiplus::Bitmap>;

// Cắt vừa khung w×h: phủ kín, giữ tỉ lệ, lấy giữa. dim: máy đang tắt, hình xám và tối. shade: dưới tối dần để chữ trắng đọc được.
static Pic pic_fit(Gdiplus::Bitmap& src, int w, int h, bool dim = false, bool shade = false) {
    w = std::max(1, w), h = std::max(1, h);
    auto out = std::make_shared<Gdiplus::Bitmap>(w, h, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(out.get());
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::ImageAttributes ia;
    ia.SetWrapMode(Gdiplus::WrapModeTileFlipXY);  // mép ảnh không pha với nền trong suốt
    if (dim) {
        const float r = .299f * .34f, e = .587f * .34f, b = .114f * .34f;
        Gdiplus::ColorMatrix m = {{{r, r, r, 0, 0}, {e, e, e, 0, 0}, {b, b, b, 0, 0}, {0, 0, 0, 1, 0}, {0, 0, 0, 0, 1}}};
        ia.SetColorMatrix(&m);
    }
    float sw = (float)src.GetWidth(), sh = (float)src.GetHeight(), k = std::min(sw / w, sh / h);
    g.DrawImage(&src, Gdiplus::RectF(0, 0, (float)w, (float)h), (sw - w * k) / 2, (sh - h * k) / 2, w * k, h * k, Gdiplus::UnitPixel, &ia);
    if (shade) {
        int t = h / 2;
        Gdiplus::LinearGradientBrush b(Gdiplus::Point(0, t - 1), Gdiplus::Point(0, h), Gdiplus::Color(0, 0, 0, 0), Gdiplus::Color(205, 0, 0, 0));
        g.FillRectangle(&b, 0, t, w, h - t);
    }
    return out;
}
static Pic pic_decode(const string& bytes) {  // JPEG, PNG, BMP trong bộ nhớ, thu về cạnh dài 1280; rỗng: không đọc được
    ComPtr<IStream> st;
    st.Attach(SHCreateMemStream((const BYTE*)bytes.data(), (UINT)bytes.size()));
    if (!st) return nullptr;
    Gdiplus::Bitmap src(st.Get());
    int w = src.GetWidth(), h = src.GetHeight(), m = std::max(w, h);
    if (src.GetLastStatus() != Gdiplus::Ok || w < 1 || h < 1) return nullptr;
    if (m > 1280) w = (int)((int64_t)w * 1280 / m), h = (int)((int64_t)h * 1280 / m);
    return pic_fit(src, w, h);
}
static string pic_jpeg(Gdiplus::Bitmap& p) {
    static const CLSID JPEG = {0x557cf401, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    static const GUID QUALITY = {0x1d5be4b5, 0xfa4a, 0x452d, {0x9c, 0xdd, 0x5d, 0xb3, 0x51, 0x05, 0xe7, 0xeb}};
    ULONG q = 80, n = 0;
    Gdiplus::EncoderParameters ep;
    ep.Count = 1;
    ep.Parameter[0].Guid = QUALITY, ep.Parameter[0].NumberOfValues = 1, ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    ep.Parameter[0].Value = &q;
    ComPtr<IStream> st;
    STATSTG z{};
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st)) || p.Save(st.Get(), &JPEG, &ep) != Gdiplus::Ok || FAILED(st->Stat(&z, STATFLAG_NONAME))) return "";
    string b((size_t)z.cbSize.QuadPart, 0);
    if (FAILED(st->Seek({}, STREAM_SEEK_SET, nullptr)) || FAILED(st->Read(b.data(), (ULONG)b.size(), &n)) || n != b.size()) return "";
    return b;
}
static string wall_jpeg() {  // hình nền PC này đang dùng, làm lại khi Windows đổi hình; rỗng: nền màu trơn hoặc không đọc được
    static std::mutex mu;
    static std::wstring made;  // file và giờ sửa của bản đang giữ
    static string jpg;
    std::lock_guard g(mu);
    wchar_t p[MAX_PATH] = L"";
    const wchar_t* roaming = _wgetenv(L"APPDATA");
    if (g_test) wcsncpy(p, (g_dir + L"\\wall.jpg").c_str(), MAX_PATH - 1);  // chạy thử: không đụng hình nền thật
    else SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, p, 0);
    std::vector<std::wstring> from{p};
    // Windows giữ sẵn một bản JPEG: dùng khi file gốc đã bị xoá hoặc là định dạng GDI+ không đọc được (HEIC, WebP)
    if (!g_test && *p && roaming) from.push_back(std::wstring(roaming) + L"\\Microsoft\\Windows\\Themes\\TranscodedWallpaper");
    std::wstring now;
    std::error_code ec;
    for (auto& f : from) now += f + L"|" + (f.empty() ? L"" : std::to_wstring(std::filesystem::last_write_time(f, ec).time_since_epoch().count())) + L"|";
    if (now == made) return jpg;
    made = now, jpg.clear();
    for (auto& f : from)
        if (Pic pic = f.empty() ? nullptr : pic_decode(read_file(f))) {
            jpg = pic_jpeg(*pic);
            break;
        }
    return jpg;
}

// TV chỉ gửi mã game; PC dựng lại danh sách và chỉ mở game có trong đó, không mở đường dẫn tuỳ ý.
struct Game { string id, name; std::wstring art, uri; };
static std::vector<string> vdf_all(const string& s, const string& key) {  // mọi giá trị "khoá" "giá trị" trong file .vdf/.acf
    std::vector<string> out;
    string k = "\"" + key + "\"";
    for (size_t p = s.find(k); p != string::npos; p = s.find(k, p + k.size())) {
        size_t a = s.find_first_not_of(" \t", p + k.size());
        if (a == string::npos || s[a] != '"') continue;
        string v;
        for (a++; a < s.size() && s[a] != '"'; a++) v += s[a] == '\\' && a + 1 < s.size() ? s[++a] : s[a];
        out.push_back(v);
    }
    return out;
}
static std::vector<Game> list_games() {
    namespace fs = std::filesystem;
    std::vector<Game> g;
    std::error_code ec;
    wchar_t sp[MAX_PATH];
    DWORD n = sizeof sp;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &n) == ERROR_SUCCESS) {
        fs::path steam(sp), cache = steam / L"appcache" / L"librarycache";
        g.push_back({"steam:bigpicture", "Steam Big Picture", L"", L"steam://open/bigpicture"});
        auto libs = vdf_all(read_file((steam / L"steamapps" / L"libraryfolders.vdf").wstring()), "path");
        if (libs.empty()) libs.push_back(utf8(steam.wstring()));
        for (auto& lib : libs)
            for (auto& e : fs::directory_iterator(fs::path(wide(lib)) / L"steamapps", ec)) {
                if (e.path().filename().wstring().rfind(L"appmanifest_", 0) != 0) continue;
                string acf = read_file(e.path().wstring());
                auto id = vdf_all(acf, "appid"), name = vdf_all(acf, "name");
                if (id.empty() || name.empty() || id[0] == "228980") continue;  // 228980: thư viện chung của Steam, không phải game
                fs::path art = cache / wide(id[0]) / L"library_600x900.jpg";
                if (!fs::exists(art, ec)) art = cache / wide(id[0] + "_library_600x900.jpg");
                g.push_back({"steam:" + id[0], name[0], fs::exists(art, ec) ? art.wstring() : L"", L"steam://rungameid/" + wide(id[0])});
            }
    }
    const wchar_t* pd = _wgetenv(L"ProgramData");
    for (auto& e : fs::directory_iterator(fs::path(pd ? pd : L"C:\\ProgramData") / L"Epic\\EpicGamesLauncher\\Data\\Manifests", ec)) {
        if (e.path().extension() != L".item") continue;
        string j = read_file(e.path().wstring()), name, app, ns, item;
        size_t c = j.find("\"AppCategories\"");
        if (c == string::npos || j.find("\"games\"", c) > j.find(']', c)) continue;  // bỏ Unreal Engine, plugin
        if (jstr(j, "DisplayName", name) && jstr(j, "AppName", app) && jstr(j, "CatalogNamespace", ns) && jstr(j, "CatalogItemId", item))
            g.push_back({"epic:" + app, name, L"",
                         wide("com.epicgames.launcher://apps/" + ns + "%3A" + item + "%3A" + app + "?action=launch&silent=true")});
    }
    std::stable_sort(g.begin() + (g.empty() || g[0].id != "steam:bigpicture" ? 0 : 1), g.end(),
                     [](auto& a, auto& b) { return _stricmp(a.name.c_str(), b.name.c_str()) < 0; });
    return g;
}
static string games_json(const std::vector<Game>& g) {
    string o = R"({"t":"games","list":[)";
    for (auto& x : g)
        o += (o.back() == '[' ? "" : ",") + string(R"({"id":")") + jesc(x.id) + R"(","name":")" + jesc(x.name) + R"(","art":)" +
             (x.art.empty() ? "false" : "true") + "}";
    return o + "]}";
}
static bool launch_game(const string& id) {
    for (auto& x : list_games())
        if (x.id == id) {
            logf("Mở game \"%s\" theo yêu cầu của TV", x.name.c_str());
            go([u = x.uri] {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                CoUninitialize();
            });
            return true;
        }
    return false;
}

// ======================= Chép dán chung =======================
// Chép chữ ở máy này thì dán được ở máy kia và ngược lại, chỉ trong lúc đang có phiên. Bỏ qua mục mà trình quản lý mật khẩu đánh dấu
// không cho theo dõi. Mọi hàm chạy ở luồng giao diện. shortcut: chỉ chữ; ảnh và file thì dùng Chuyển file.
#define WM_APP_CLIP (WM_APP + 5)  // lParam: const string* chữ nhận từ máy kia, gửi bằng SendMessage để chép xong mới tới phím dán
constexpr size_t CLIP_MAX = 256 << 10;
static std::atomic<bool> g_clip{true};  // cửa sổ điều khiển PC khác: có dùng chung không
static string g_clip_last;              // chữ vừa gửi đi hoặc vừa nhận về: không gửi vòng lại
static bool clip_open() {
    for (int i = 0; i < 10; i++, Sleep(10)) if (OpenClipboard(g_hwnd)) return true;  // app khác đang giữ
    return false;
}
static string clip_get() {
    if (g_test) return read_file(g_dir + L"\\clip.txt");  // chạy thử: không đụng clipboard thật
    static const UINT hidden = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (IsClipboardFormatAvailable(hidden) || !IsClipboardFormatAvailable(CF_UNICODETEXT) || !clip_open()) return "";
    string s;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        if (auto p = (const wchar_t*)GlobalLock(h)) s = utf8(p), GlobalUnlock(h);
    CloseClipboard();
    return s;
}
static void clip_set(const string& in) {
    string s;  // Windows xuống dòng bằng \r\n, iPhone và trình duyệt chỉ \n
    for (char c : in) if (c != '\r') s += c == '\n' ? "\r\n" : string(1, c);
    g_clip_last = s;
    if (g_test) {
        std::ofstream(std::filesystem::path(g_dir + L"\\clip.txt"), std::ios::binary) << s;
        PostMessageW(g_hwnd, WM_CLIPBOARDUPDATE, 0, 0);
        return;
    }
    std::wstring w = wide(s);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (!h) return;
    memcpy(GlobalLock(h), w.c_str(), (w.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(h);
    bool ok = false;
    if (clip_open()) {
        EmptyClipboard();
        ok = SetClipboardData(CF_UNICODETEXT, h);
        CloseClipboard();
    }
    if (!ok) GlobalFree(h);
}
static string clip_msg(const string& s) { return R"({"t":"clip","s":")" + jesc(s) + "\"}"; }
static void clip_recv(const string& m) {  // từ luồng mạng
    string x;
    if (jstr(m, "s", x) && !x.empty() && x.size() <= CLIP_MAX * 2 && g_hwnd) SendMessageW(g_hwnd, WM_APP_CLIP, 0, (LPARAM)&x);
}

struct Session;
static std::mutex g_cmu;
static Session* g_current = nullptr;

// Lần chuyển file gần nhất, hiện ngay trên trang Chuyển file (trước chỉ có trong Nhật ký)
static std::mutex g_lastfmu;
static std::wstring g_lastfile;
static void last_file(const std::wstring& s) {
    std::lock_guard g(g_lastfmu);
    g_lastfile = s;
}

struct Session {
    Tls t;
    std::atomic<bool> stop{false}, want_key{true}, restart{false};
    std::atomic<uint64_t> frames{0}, bytes{0};
    std::atomic<int> live_mbps{0};  // bitrate đang dùng sau khi tự điều chỉnh theo mạng
    std::mutex info_mu;
    string enc_name, peer = "?";
    int vw = 0, vh = 0, vdisp = 0, vouts = 0;  // cỡ hình đang phát; màn hình thứ mấy trên tổng số
    bool client_hevc = false;  // client báo giải mã được HEVC
    std::atomic<bool> sound{false};  // client đang bật tiếng
    std::atomic<bool> clip{false};   // client dùng chép dán chung
    std::atomic<int> disp{-1}; // màn hình client muốn xem (TV làm màn hình phụ); -1 = theo cài đặt trên PC
    RECT mon{};                // màn hình đang phát trên desktop ảo (info_mu)
    std::atomic<int> fitw{0}, fith{0};  // kích thước màn hình client (TV): phát vừa đúng, không để TV co giãn
    std::atomic<bool> match{false};     // client muốn PC tạm đổi độ phân giải cho khớp (nét nhất)
    std::wstring moded;                 // màn hình PC đã đổi chế độ (luồng hình), trả lại khi tắt hoặc hết phiên
    Gamepad pad;               // tay cầm ảo của TV, chỉ luồng đọc dùng
    // Đường hình UDP (app iPhone báo "udp"): khoá và mã phiên mới cho mỗi phiên, gửi cho iPhone trong TLS
    bool udp_want = false;
    uint8_t ukey[32]{};
    uint32_t usid = 0;
    std::atomic<uint64_t> useq{0}, usent{0};  // số thứ tự gói PC gửi (luồng hình và luồng UDP cùng tăng); số mảnh hình đã gửi
    std::atomic<uint32_t> ufno{0};            // số khung gửi qua UDP, liên tục qua các lần phát lại
    std::mutex umu;                           // các trường dưới: luồng UDP ghi, luồng hình đọc
    sockaddr_in upeer{}, ucand{};             // địa chỉ đã xác minh; địa chỉ đang chờ trả thử thách
    uint64_t uchal = 0;
    bool uvalid = false;
    Replay urep;
    ULONGLONG ulast = 0;                      // lúc nhận gói hợp lệ gần nhất; im 3 giây thì quay về TCP
    std::atomic<ULONGLONG> usent_at{0};       // lúc gửi xong khung gần nhất
    ULONGLONG utail = 400;                    // chờ chừng này mà máy xem vẫn thiếu khung cuối thì gửi lại hình
    uint32_t fb_recv = 0, fb_fixed = 0, fb_lost = 0;  // iPhone báo (cộng dồn): mảnh nhận, mảnh dựng lại nhờ FEC, khung mất
    ~Session() { SecureZeroMemory(ukey, sizeof ukey); restore_mode(); }
    void restore_mode() {
        if (moded.empty()) return;
        ChangeDisplaySettingsExW(moded.c_str(), nullptr, nullptr, 0, nullptr);  // về chế độ lưu trong registry
        logf("Trả lại độ phân giải cũ của màn hình PC");
        moded.clear();
    }
    bool udp_on() {
        std::lock_guard g(umu);
        return uvalid && GetTickCount64() - ulast < 3000 && useq < udp::MAXSEQ;
    }
    // Gửi một khung qua UDP. Khung lớn (khung khoá) giãn ra sau 64 gói, 32 gói mỗi ms, để không tràn hàng đợi router/4G.
    void udp_send(Gcm& g, const string& msg, std::vector<std::vector<uint8_t>>& shards) {
        sockaddr_in to;
        {
            std::lock_guard l(umu);
            to = upeer;
        }
        usent_at = GetTickCount64();  // trước khi tăng số khung: báo cáo tới lúc đang gửi không bị hiểu là mất khung cuối
        udp_shards(++ufno, msg, shards);
        int i = 0;
        for (auto& b : shards) {
            string p = seal_packet(g, udp::VIDEO, usid, ++useq, udp::DOWN, b.data(), b.size());
            sendto(g_udp, p.data(), (int)p.size(), 0, (sockaddr*)&to, sizeof to);
            if (++i >= 64 && i % 32 == 0) Sleep(1);
        }
        usent += shards.size(), usent_at = GetTickCount64();
    }
    explicit Session(SOCKET s) : t(s) {
        sockaddr_in a{};
        int n = sizeof a;
        char b[32];
        if (!getpeername(s, (sockaddr*)&a, &n) && inet_ntop(AF_INET, &a.sin_addr, b, sizeof b)) peer = b;
    }

    std::atomic<const char*> dark{nullptr};  // vì sao chưa chụp được màn hình: máy xem nhận trong pong và hiện nguyên văn
    // Windows không cho app thường chụp màn hình khoá và hộp hỏi quyền quản trị. Giữ phiên, thử lại tới khi có hình.
    bool see(Capture& cap, int want) {
        if (cap.init(want)) return true;
        const char* why = !cap.outs ? "PC không có màn hình nào đang bật. Bật màn hình của PC, hình sẽ tự hiện lại."
            : cap.err == E_ACCESSDENIED || cap.err == DXGI_ERROR_SESSION_DISCONNECTED
                ? "PC đang khoá hoặc Windows đang hỏi quyền quản trị. Mở khoá hay trả lời ngay trên PC, hình sẽ tự hiện lại."
                : "PC chưa chụp được màn hình của nó và đang thử lại. Mở Remote Desk trên PC, xem nhật ký ở trang Khác.";
        if (why != dark.exchange(why)) logf("Chưa chụp được màn hình (0x%08lX): %s", (unsigned long)cap.err, why);
        Sleep(500);
        return false;
    }
    // Một lượt phát với cài đặt hiện tại; trả về khi dừng, khi đổi cài đặt (restart), khi chưa chụp được màn hình hoặc lỗi.
    void stream_once() {
        Capture cap;
        Encoder enc;
        int fps = g_fps, mbps = g_mbps, width = g_width, want = disp >= 0 ? disp.load() : g_disp.load();
        if (!see(cap, want)) return;
        if (want > 0 && !cap.desk.left && !cap.desk.top)
            logf("Không có màn hình %d nên phát màn hình chính. Muốn TV là màn hình phụ thì cài driver màn hình ảo (xem trang Hình ảnh)", want + 1);
        else if (want > 0) SetCursorPos((cap.desk.left + cap.desk.right) / 2, (cap.desk.top + cap.desk.bottom) / 2);  // chuột sang màn hình đó

        if (!match && !moded.empty()) { restore_mode(); Sleep(300); if (!see(cap, want)) return; }
        if (match && fitw > 0 && moded.empty()) {
            string md = set_mode(cap.name, fitw, fith);
            if (!md.empty()) {
                moded = cap.name;
                logf("Tạm đổi màn hình PC sang %s cho khớp TV (hết phiên thì trả lại)", md.c_str());
                Sleep(300);
                if (!see(cap, want)) return;
            } else if (cap.w != fitw || cap.h != fith) logf("Màn hình PC không có chế độ hợp với TV %dx%d, giữ nguyên", fitw.load(), fith.load());
        }
        int dw, dh;
        bool want_hevc = g_hevc && client_hevc;
        auto open = [&](bool hevc) {
            fit_size(cap.w, cap.h, width, fitw, fith, dw, dh, hevc ? 8192 : 4096);
            return enc.init(dw, dh, fps, mbps, 0, hevc);
        };
        if (!(want_hevc && open(true)) && !open(false)) {
            const char* why = "PC không mở được bộ mã hoá hình và đang thử lại. Chọn độ phân giải thấp hơn trong app trên PC, hoặc khởi động lại PC.";
            if (why != dark.exchange(why)) logf("Không mở được encoder %dx%d", dw, dh);
            Sleep(1000);
            return;
        }
        if (want_hevc && !enc.hevc) logf("Máy này không mã hoá được HEVC, dùng H.264");
        dark = nullptr;
        {
            std::lock_guard g(info_mu);
            enc_name = enc.name, vw = dw, vh = dh, mon = cap.desk, vdisp = cap.idx, vouts = cap.outs;
        }
        logf("Phát tới %s: %dx%d, %d fps, %d Mbps, %s", peer.c_str(), dw, dh, fps, mbps, enc.name.c_str());
        const size_t nvsz = (size_t)dw * dh * 3 / 2;
        std::vector<string> out;
        auto period = std::chrono::microseconds(1000000 / fps);
        auto win = Clock::now();
        Clock::duration busy{};  // thời gian bị kẹt khi gửi trong giây hiện tại
        int cur = mbps, calm = 0;
        bool abr_warned = false;
        live_mbps = mbps;
        // Hai luồng chồng nhau: luồng chụp lo chụp + con trỏ + đổi màu (~11 ms/khung 1080p), luồng này lo mã hoá và gửi.
        // Nối đuôi nhau thì mỗi khung ~22 ms, chỉ được ~45 khung/s dù game chạy 60+.
        std::mutex qm;
        std::condition_variable qc;
        std::vector<uint8_t> slot(nvsz), work(nvsz);  // slot: khung mới nhất chờ mã hoá; chưa kịp lấy thì bị khung sau ghi đè
        bool ready = false;
        std::thread capt([&] {
            std::vector<uint8_t> buf(nvsz);
            auto next = Clock::now();  // hạn khung kế theo lịch (giữ nhịp trung bình đúng fps)
            bool dirty = true;
            while (!stop && !restart) {
                int r = cap.grab((UINT)(period.count() / 2000 + 1));
                if (r < 0) {  // khoá máy, hộp hỏi quyền, đổi độ phân giải...
                    Sleep(100);
                    RECT was = cap.desk;
                    if (see(cap, want)) {
                        dark = nullptr;
                        if (!EqualRect(&was, &cap.desk)) restart = true;  // cỡ hay vị trí khác: tính lại hình và chỗ bấm chuột
                    }
                    dirty = true;
                    continue;
                }
                dirty |= r > 0;
                bool key = want_key.load();  // xin khung khoá khi màn hình đứng yên: mã hoá lại hình cuối
                // Nhận sớm tới 1/4 nhịp rồi dời hạn theo lịch: game 64 khung/s mà đòi đủ 16,7 ms mỗi khung thì khung đến
                // sớm 1 ms bị bỏ, chỉ còn ~45 khung/s. Tụt nhịp thì không dồn khung bù.
                auto now = Clock::now();
                if ((!dirty && !key) || cap.bgra.empty() || (now < next - period / 4 && !key)) continue;
                next = std::max(next + period, now - period / 2), dirty = false;
                cap.cursor(true);
                bgra_to_nv12(cap.bgra.data(), cap.w, cap.h, buf.data(), dw, dh);
                cap.cursor(false);
                {
                    std::lock_guard g(qm);
                    slot.swap(buf), ready = true;
                }
                qc.notify_one();
            }
            qc.notify_one();
        });
        std::unique_ptr<Gcm> ug;  // khoá mã hoá gói hình của luồng này
        if (udp_want) ug = std::make_unique<Gcm>(ukey);
        std::vector<std::vector<uint8_t>> shards;
        bool via_udp = false;
        uint64_t sent0 = 0;  // số đếm đầu cửa sổ một giây để tính tỉ lệ mất gói của đường UDP
        uint32_t recv0 = 0, lost0 = 0;
        auto send = [&]() {
            for (auto& o : out) {
                auto t0 = Clock::now();
                // byte đầu: bit 0 = khung khoá, bit 1 = HEVC
                string msg = string(1, (char)(is_key(o, enc.hevc) | (enc.hevc ? 2 : 0))) + o;
                if (bool u = ug && udp_on(); u != via_udp) {  // đổi đường: xin khung khoá để iPhone giải lại từ đầu
                    via_udp = u, want_key = true;
                    sent0 = usent;
                    std::lock_guard l(umu);
                    recv0 = fb_recv, lost0 = fb_lost;
                    logf(u ? "Hình đi đường UDP, mã hoá AES-256-GCM, 20%% gói dư" : "Quay về gửi hình qua TCP");
                }
                if (via_udp) udp_send(*ug, msg, shards);
                else if (!ws_send(t, 2, msg)) return false;
                busy += Clock::now() - t0;
                frames++, bytes += o.size();
            }
            out.clear();
            return true;
        };
        for (int64_t n = 1; !stop && !restart;) {
            bool got;
            {  // còn khung đang mã hoá thì chỉ chờ 2 ms để gói xong được gửi ngay
                std::unique_lock lk(qm);
                qc.wait_for(lk, enc.pending ? std::chrono::microseconds(2000) : period, [&] { return ready || stop || restart; });
                got = ready;
                if (got) work.swap(slot), ready = false;
            }
            enc.drain(out);
            if (!send()) { stop = true; break; }
            if (auto now = Clock::now(); now - win >= std::chrono::seconds(1)) {  // mỗi giây: mạng có theo kịp bitrate không
                double frac = std::chrono::duration<double>(busy).count() / std::chrono::duration<double>(now - win).count();
                if (via_udp) {  // gửi UDP không bị chặn: dựa vào iPhone báo mất. Mất khung (FEC không cứu nổi) thì hạ, mất >5% gói thì giữ
                    uint64_t sent = usent;
                    uint32_t rcv, lost;
                    {
                        std::lock_guard l(umu);
                        rcv = fb_recv, lost = fb_lost;
                    }
                    double loss = sent > sent0 ? 1.0 - double(rcv - recv0) / double(sent - sent0) : 0;
                    frac = lost != lost0 ? 1.0 : loss > 0.05 ? 0.3 : 0.0;
                    sent0 = sent, recv0 = rcv, lost0 = lost;
                }
                int want = adapt_bitrate(cur, mbps, frac, calm);
                if (want != cur && enc.setv(CODECAPI_AVEncCommonMeanBitRate, want * 1000000)) {
                    logf(want < cur ? "Mạng chậm: hạ bitrate %d → %d Mbps" : "Mạng ổn lại: nâng bitrate %d → %d Mbps", cur, want);
                    cur = want, live_mbps = want;
                } else if (want != cur && !abr_warned) {
                    logf("Encoder không cho đổi bitrate khi đang phát; hãy hạ bitrate bằng tay nếu hình bị trễ");
                    abr_warned = true;
                }
                win = now, busy = {};
            }
            if (!got) continue;
            if (!enc.encode(work.data(), n++, want_key.exchange(false), out)) { logf("Encoder lỗi"); stop = true; break; }
            if (!send()) { stop = true; break; }
        }
        capt.join();
        enc.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }

    void video() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);  // chỉ xem, không bấm gì: PC này không ngủ. Hết luồng là thôi
        while (!stop) restart = false, want_key = true, stream_once();
        CoUninitialize();
        shutdown(t.s, SD_BOTH);  // để vòng đọc thoát
    }

    // 4000 = thiết bị khác đã kết nối, 4001 = PC ngắt (client không tự nối lại)
    void kick(int code, const char* reason) {
        ws_send(t, 8, string{(char)(code >> 8), (char)(code & 255)} + reason);
        shutdown(t.s, SD_BOTH);
    }

    // Chuyển file trên cùng cổng, mỗi file một kết nối HTTPS riêng để không chặn luồng hình:
    //   POST /upload?name=...  iPhone gửi lên, lưu vào Tải về\Remote Desk;   GET /file?id=...  iPhone tải file PC mời gửi.
    // Xác thực bằng khoá thiết bị (header X-Token) như lúc vào phiên, sai thì tính vào khoá IP chống dò.
    void files(const string& req, const string& low, const string& method, const string& path, const string& query) {
        auto reply = [&](const char* status, const string& body) {
            string r = string("HTTP/1.1 ") + status + "\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            t.send(r.data(), r.size());
        };
        if (auth_locked(peer)) return reply("429 Too Many Requests", R"({"error":"locked"})");
        if (!token_ok(header(req, low, "x-token"))) {
            auth_failed(peer);
            return reply("401 Unauthorized", R"({"error":"token"})");
        }
        DWORD to = 30000;  // iPhone mất mạng giữa chừng thì bỏ, không treo luồng
        setsockopt(t.s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
        if (method == "POST" && path == "/upload") {
            string cl = header(req, low, "content-length");
            if (cl.empty() || cl.size() > 15 || cl.find_first_not_of("0123456789") != string::npos)
                return reply("411 Length Required", R"({"error":"length"})");
            uint64_t len = std::stoull(cl);
            string name = url_dec(qparam(query, "name"));
            auto dst = recv_file(t, len, name);
            if (dst.empty()) {
                logf("Nhận \"%s\" không trọn vẹn, đã bỏ", name.c_str());
                return reply("400 Bad Request", R"({"error":"incomplete"})");
            }
            name = utf8(dst.filename().wstring());
            logf("Đã nhận \"%s\" (%s), lưu trong Tải về\\Remote Desk", name.c_str(), human(len).c_str());
            last_file(L"Vừa nhận " + wide(name) + L" (" + wide(human(len)) + L")");
            return reply("200 OK", R"({"ok":true,"name":")" + jesc(name) + "\"}");
        }
        if (method == "GET" && path == "/file") {
            Offer o;
            std::ifstream f;
            if (find_offer(qparam(query, "id"), o)) f.open(std::filesystem::path(o.path), std::ios::binary);
            if (!f.is_open()) return reply("404 Not Found", R"({"error":"id"})");  // ifstream chưa mở thì !f vẫn là false
            string h = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " + std::to_string(o.size) +
                       "\r\nConnection: close\r\n\r\n";
            uint64_t sent = 0;
            std::vector<char> b(1 << 16);
            bool ok = t.send(h.data(), h.size());
            while (ok && (f.read(b.data(), b.size()) || f.gcount())) {
                ok = t.send(b.data(), (size_t)f.gcount());
                if (ok) sent += f.gcount();
            }
            logf(sent == o.size ? "Đã gửi xong \"%s\"" : "Gửi \"%s\" bị ngắt giữa chừng", o.name.c_str());
            return;
        }
        if (method == "GET" && path == "/art") {  // ảnh bìa game cho màn chọn game trên TV, hình nền
            string id = url_dec(qparam(query, "id")), img;
            if (id == "wall") img = wall_jpeg();  // hình nền máy này, cho màn hình chọn máy
            else for (auto& g : list_games()) if (g.id == id && !g.art.empty()) img = read_file(g.art);
            if (img.empty()) return reply("404 Not Found", R"({"error":"id"})");
            string h = "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: " + std::to_string(img.size()) +
                       "\r\nConnection: close\r\n\r\n";
            t.send(h.data(), h.size()) && t.send(img.data(), img.size());
            return;
        }
        reply("405 Method Not Allowed", R"({"error":"method"})");
    }

    void run() {
        if (!t.handshake()) return;
        size_t e;
        while ((e = t.plain.find("\r\n\r\n")) == string::npos) if (t.plain.size() > 16384 || !t.fill()) return;
        string req = t.plain.substr(0, e + 2), low = req;
        t.plain.erase(0, e + 4);
        std::transform(low.begin(), low.end(), low.begin(), ::tolower);
        size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        string path = sp1 == string::npos || sp2 == string::npos ? "" : req.substr(sp1 + 1, sp2 - sp1 - 1);
        string query = path.find('?') == string::npos ? "" : path.substr(path.find('?') + 1);
        path = path.substr(0, path.find('?'));
        if (path == "/upload" || path == "/file" || path == "/art") return files(req, low, req.substr(0, sp1), path, query);
        size_t kp = low.find("\r\nsec-websocket-key:");
        if (kp == string::npos || path != "/ws") {
            string body, ct = "text/html; charset=utf-8", status = "200 OK";
            if (path == "/") body = read_file(g_dir + L"\\remote_desktop.html");
            else if (path == "/remote.cer") body.assign((char*)g_cert->pbCertEncoded, g_cert->cbCertEncoded), ct = "application/x-x509-ca-cert";
            else status = "404 Not Found", ct = "text/plain", body = "not found";
            string r = "HTTP/1.1 " + status + "\r\nContent-Type: " + ct + "\r\nContent-Length: " + std::to_string(body.size()) +
                       "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" + body;
            t.send(r.data(), r.size());
            return;
        }
        kp += 20;
        string key = req.substr(kp, req.find("\r\n", kp) - kp);
        key.erase(0, key.find_first_not_of(' '));
        key.erase(key.find_last_not_of(' ') + 1);
        string r = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                   ws_accept(key) + "\r\n\r\n";
        if (!t.send(r.data(), r.size())) return;

        int op;
        string m, user, pass, tok, issued, pair;
        if (!ws_read(t, op, m)) return;
        jstr(m, "user", user);
        jstr(m, "pass", pass);
        jstr(m, "token", tok);
        jstr(m, "pair", pair);
        size_t hv = jfind(m, "hevc");
        client_hevc = hv != string::npos && m.compare(hv, 4, "true") == 0;
        double dv;
        if (jnum(m, "disp", dv) && dv >= 0 && dv < 16) disp = (int)dv;
        double fw, fh;
        if (jnum(m, "fw", fw) && jnum(m, "fh", fh) && fw >= 320 && fh >= 240 && fw <= 7680 && fh <= 4320) fitw = (int)fw, fith = (int)fh;
        size_t av = jfind(m, "audio"), cv = jfind(m, "clip");
        sound = av != string::npos && m.compare(av, 4, "true") == 0;
        clip = cv != string::npos && m.compare(cv, 4, "true") == 0;
        size_t mv = jfind(m, "match");
        match = mv != string::npos && m.compare(mv, 4, "true") == 0;
        size_t uv = jfind(m, "udp");
        udp_want = g_udp != INVALID_SOCKET && uv != string::npos && m.compare(uv, 4, "true") == 0;
        bool local = is_private(peer);
        if (auth_locked(peer)) {
            ws_send(t, 1, R"({"t":"locked"})");
            return;
        }
        bool ok = token_ok(tok);
        if (!ok && !pair.empty()) {  // quét mã QR trên PC: mã dùng một lần thay cho mật khẩu
            if (!pair_ok(pair)) {
                auth_failed(peer);
                Sleep(1000);
                ws_send(t, 1, R"({"t":"badpair"})");
                return;
            }
            ok = true;
            issued = issue_token();
            logf("Đã ghép iPhone bằng mã QR (%s): đã cấp khoá cho thiết bị mới", peer.c_str());
        }
        if (!ok && !has_account()) {
            ws_send(t, 1, R"({"t":"noaccount"})");
            return;
        }
        if (!ok && !pass.empty()) {
            if (!local && net_login_blocked()) {
                ws_send(t, 1, R"({"t":"locked"})");
                return;
            }
            ok = check_login(user, pass);
            SecureZeroMemory(pass.data(), pass.size());
            if (ok) {
                issued = issue_token();
                logf("Đăng nhập tài khoản từ %s: đã cấp khoá cho thiết bị mới", peer.c_str());
            }
        }
        if (!ok) {
            auth_failed(peer);
            if (!local) net_login_failed();
            Sleep(1000);  // chậm lại để khỏi dò
            ws_send(t, 1, R"({"t":"badlogin"})");
            return;
        }
        auth_ok(peer);
        DWORD to = 120000;  // máy xem báo nhịp mỗi giây (trang web ở thẻ ẩn: mỗi phút); im lâu hơn là đã mất mạng, để PC còn được ngủ
        setsockopt(t.s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
        if (!local && issued.empty()) logf("Thiết bị đã đăng nhập vào từ Internet (%s)", peer.c_str());
        string udpj;  // khoá đường hình UDP: chỉ gửi trong TLS, mới cho mỗi phiên
        if (udp_want) {
            BCryptGenRandom(nullptr, ukey, sizeof ukey, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            while (!usid) BCryptGenRandom(nullptr, (PUCHAR)&usid, sizeof usid, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            udpj = R"(,"udp":{"key":")" + b64(ukey, sizeof ukey) + R"(","sid":)" + std::to_string(usid) + "}";
        }
        {
            std::lock_guard g(g_cmu);
            if (g_current) g_current->kick(4000, "client khác đã kết nối");
            g_current = this;
        }
        string km = read_file(g_dir + L"\\remote_keymap.json");
        string addrs;  // mọi địa chỉ của PC (LAN, Tailscale, IP công khai) để app tự chọn khi ở nhà hay ở ngoài
        for (auto& a : client_addrs()) addrs += (addrs.empty() ? "\"" : ",\"") + a + "\"";
        ws_send(t, 1, R"({"t":"hello","name":")" + jesc(pc_name()) + R"(","addrs":[)" + addrs + "]" + (issued.empty() ? "" : R"(,"token":")" + issued + "\"") +
                          R"(,"keymap":)" + (km.empty() ? string("null") : km) + udpj + "}");
        std::thread vt(&Session::video, this), at([this] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            capture_sound(stop, sound, [this](const string& p) { return ws_send(t, 2, p); });
            CoUninitialize();
        });
        while (ws_read(t, op, m)) {
            string ty;
            if (op != 1 || !jstr(m, "t", ty)) continue;
            if (ty == "key") want_key = true;
            else if (ty == "ping") {
                size_t p = jfind(m, "c"), q = p == string::npos ? p : m.find_first_not_of("-0123456789.eE+", p);
                const char* why = dark;
                std::lock_guard g(info_mu);
                ws_send(t, 1, R"({"t":"pong","c":)" + (p == string::npos ? string("0") : m.substr(p, q - p)) + R"(,"enc":")" +
                                  jesc(enc_name) + R"(","size":[)" + std::to_string(vw) + "," + std::to_string(vh) + R"(],"q":[)" +
                                  std::to_string(g_width) + "," + std::to_string(g_fps) + "," + std::to_string(g_mbps) + "," +
                                  (g_hevc ? "1" : "0") + R"(],"disp":[)" + std::to_string(vdisp) + "," + std::to_string(vouts) + "]" +
                                  (why ? string(R"(,"dark":")") + why + "\"" : "") + "}");
            } else if (ty == "quality") {  // iPhone đổi chất lượng: giá trị bất kỳ trong khoảng cho phép
                const char* key[] = {"w", "fps", "mbps", "hevc"};
                for (int grp = 0; grp < 4; grp++) {
                    double v;
                    if (!jnum(m, key[grp], v)) continue;
                    int iv = grp == 3 ? (v != 0) : (int)v;
                    if (quality_ok(grp, iv) && g_hwnd) PostMessageW(g_hwnd, WM_APP_SET, grp, iv);  // áp dụng, lưu, phát lại ở luồng giao diện
                }
                double dv;
                if (jnum(m, "disp", dv) && dv >= 0 && dv < 16) disp = (int)dv, restart = true;  // TV đổi màn hình phát
                if (jnum(m, "match", dv)) match = dv != 0, restart = true;
            } else if (ty == "pad") {  // tay cầm của TV -> tay cầm Xbox ảo
                vigem::Report r;
                bool first = !pad.failed && !pad.serial;
                if (pad_report(m, r) && !pad.send(r) && first) {
                    logf("Máy đang kết nối có tay cầm nhưng PC này chưa cài ViGEmBus (driver tay cầm ảo): tải ở github.com/nefarius/ViGEmBus/releases");
                    ws_send(t, 1, R"({"t":"nopad"})");
                } else if (first && pad.serial) logf("Đã cắm tay cầm Xbox ảo cho máy đang kết nối");
            } else if (ty == "clip") {
                double on;
                if (jnum(m, "on", on)) clip = on != 0;
                else if (clip) clip_recv(m);
            } else if (ty == "audio") {
                double on;
                if (jnum(m, "on", on)) sound = on != 0;
            } else if (ty == "games") {
                ws_send(t, 1, games_json(list_games()));
            } else if (ty == "launch") {
                string id;
                if (jstr(m, "id", id)) launch_game(id);
            } else if (ty == "keymap") {
                size_t p = jfind(m, "data");
                string d = p == string::npos ? "" : m.substr(p, m.size() - p - 1);
                if (d.size() > 1 && d.size() < 65536 && d.front() == '[' && d.back() == ']')
                    std::ofstream(std::filesystem::path(g_dir + L"\\remote_keymap.json"), std::ios::binary) << d;
            } else {
                std::vector<INPUT> in;
                RECT mn;
                {
                    std::lock_guard g(info_mu);
                    mn = mon;
                }
                if (translate(m, in, &mn)) { if (!in.empty()) SendInput((UINT)in.size(), in.data(), sizeof(INPUT)); }
                else logf("Bỏ tin nhắn lạ: %.200s", m.c_str());
            }
        }
        stop = true;
        vt.join(), at.join();
        std::lock_guard g(g_cmu);
        if (g_current == this) g_current = nullptr;
    }
};

// Luồng nhận UDP: gói HELLO/FEEDBACK của iPhone. Bỏ gói lạ trước khi giải mã; địa chỉ mới phải trả đúng thử thách
// (gửi kèm ACK, không lớn hơn gói nhận) thì hình mới chuyển sang đó.
static void udp_loop() {
    using namespace udp;
    std::vector<uint8_t> body;
    std::unique_ptr<Gcm> g;
    uint32_t gsid = 0;
    char buf[2048];
    for (;;) {
        sockaddr_in from{};
        int fl = sizeof from;
        int n = recvfrom(g_udp, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() != WSAECONNRESET) Sleep(10);  // ICMP "cổng đóng" sau một lần gửi: bỏ qua
            continue;
        }
        const uint8_t* p = (const uint8_t*)buf;
        if (n < HDR + 8 + TAG || (p[0] != HELLO && p[0] != FEEDBACK) || from.sin_family != AF_INET) continue;
        uint32_t sid = (uint32_t)get_be(p + 2, 4);
        uint64_t seq = get_be(p + 6, 8);
        std::lock_guard l(g_cmu);  // giữ phiên sống trong lúc xử lý
        Session* s = g_current;
        if (!s || !s->udp_want || sid != s->usid) continue;
        {
            std::lock_guard u(s->umu);
            if (!s->urep.check(seq)) continue;
        }
        if (!g || gsid != sid) g = std::make_unique<Gcm>(s->ukey), gsid = sid;
        if (!open_packet(*g, UP, p, n, body)) continue;  // sai khoá hoặc bị sửa
        std::lock_guard u(s->umu);
        if (!s->urep.check(seq)) continue;
        s->urep.accept(seq);
        s->ulast = GetTickCount64();
        if (s->uvalid && same_addr(from, s->upeer)) {
            if (body.size() < 24) continue;
            s->fb_recv = (uint32_t)get_be(&body[8], 4), s->fb_fixed = (uint32_t)get_be(&body[12], 4), s->fb_lost = (uint32_t)get_be(&body[16], 4);
            // Màn hình đứng yên đúng lúc khung cuối bị mất: không còn khung sau để máy xem biết mà xin, nên PC tự gửi lại hình.
            // Mỗi lần gửi lại thì chờ gấp đôi: mạng trễ cao không bị dồn khung khoá.
            if ((uint32_t)get_be(&body[20], 4) >= s->ufno) s->utail = 400;
            else if (s->ulast - s->usent_at > s->utail) s->want_key = true, s->usent_at = s->ulast, s->utail = std::min<ULONGLONG>(s->utail * 2, 8000);
            continue;
        }
        if (s->uchal && get_be(body.data(), 8) == s->uchal && same_addr(from, s->ucand)) {  // trả đúng thử thách
            s->upeer = from, s->uvalid = true, s->uchal = 0;
            continue;
        }
        if (!s->uchal || !same_addr(from, s->ucand)) {
            s->ucand = from;
            while (!s->uchal) BCryptGenRandom(nullptr, (PUCHAR)&s->uchal, sizeof s->uchal, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        }
        uint8_t ch[8];
        put_be(ch, s->uchal, 8);
        string a = seal_packet(*g, ACK, sid, ++s->useq, DOWN, ch, sizeof ch);
        sendto(g_udp, a.data(), (int)a.size(), 0, (sockaddr*)&from, sizeof from);
    }
}

// PC gửi file: báo iPhone đang kết nối, iPhone tự tải về qua GET /file. Chạy ở luồng riêng: gửi tin có thể chờ luồng hình.
static void offer_files(std::vector<std::wstring> paths) {
    std::lock_guard g(g_cmu);  // giữ g_current sống trong lúc gửi
    if (!g_current) { logf("Chưa có máy nào đang kết nối để gửi file"); return; }
    for (auto& p : paths) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) { logf("Bỏ qua thư mục %s: chỉ gửi được file", utf8(p).c_str()); continue; }
        Offer o{p, utf8(std::filesystem::path(p).filename().wstring()), std::filesystem::file_size(p, ec), GetTickCount64() + 3600000};
        uint8_t r[16];
        BCryptGenRandom(nullptr, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        string id = hexs(r, sizeof r);
        {
            std::lock_guard g2(g_offmu);
            g_offers[id] = o;
        }
        ws_send(g_current->t, 1, R"({"t":"file","id":")" + id + R"(","name":")" + jesc(o.name) + R"(","size":)" + std::to_string(o.size) + "}");
        logf("Đang gửi \"%s\" (%s) sang máy đang kết nối", o.name.c_str(), human(o.size).c_str());
        last_file(L"Đang gửi " + wide(o.name) + L" (" + wide(human(o.size)) + L")");
    }
}

// ======================= Tự cập nhật =======================
// Kiểm GitHub Release lúc mở app (sau 1 phút) và mỗi 6 giờ. Bản cài bằng bộ cài thì tự tải bộ cài mới, kiểm SHA-256 theo
// GitHub, rồi chạy im lặng khi không có iPhone nào đang điều khiển; bộ cài đóng app này rồi mở lại bản mới (/R).
static const wchar_t* RELEASES = L"https://github.com/ductruongvu23/remote-desk/releases/latest";
static std::mutex g_updmu;
static Release g_rel;  // bản mới hơn đang có trên GitHub (tag rỗng: chưa có)
static std::atomic<bool> g_updating{false}, g_autoupdate{true};
static Release latest_update() {
    std::lock_guard g(g_updmu);
    return g_rel;
}
static bool installed_copy() {  // chạy từ thư mục bộ cài đã cài (không phải bản zip hay bản tự build)?
    wchar_t b[MAX_PATH];
    DWORD n = sizeof b;
    return !RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RemoteDesk", L"InstallLocation",
                         RRF_RT_REG_SZ, nullptr, b, &n) &&
           !lstrcmpiW(b, g_dir.c_str());
}
static void update_now(Release r, bool byself) {
    if (g_updating.exchange(true)) return;
    logf("Đang tải Remote Desk %s…", r.tag.c_str());
    size_t h = r.url.find('/', 8);
    string body = h == string::npos ? "" : https_get(wide(r.url.substr(8, h - 8)).c_str(), wide(r.url.substr(h)));
    bool ok = r.sha.empty() ? body.size() > 200000 && body.starts_with("MZ") : sha256_hex(body) == r.sha;
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring exe = std::wstring(tmp) + L"RemoteDesk-Setup-" + wide(safe_name(r.tag)) + L".exe";
    if (ok) ok = (bool)(std::ofstream(std::filesystem::path(exe), std::ios::binary) << body);
    // /D phải đứng cuối và không có ngoặc kép (quy ước NSIS). Tự cập nhật thì mở lại thu nhỏ, không nhảy ra trước game đang chơi.
    std::wstring args = std::wstring(byself ? L"/S /R=min" : L"/S /R") + L" /D=" + g_dir;
    if (ok) ok = (INT_PTR)ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), nullptr, SW_HIDE) > 32;
    if (ok) {
        logf("Đang cài Remote Desk %s, app sẽ tự mở lại", r.tag.c_str());
        return;  // bộ cài sẽ đóng app này
    }
    logf("Không cập nhật được lên %s (tải %s): thử lại sau", r.tag.c_str(), human(body.size()).c_str());
    {
        std::lock_guard g(g_updmu);
        g_rel = {};  // lần kiểm sau (6 giờ) tìm lại
    }
    g_updating = false;
}
static std::atomic<bool> g_checking{false};
static bool check_update() {  // false: không hỏi được GitHub
    Release r;
    bool got = parse_release(https_get(L"api.github.com", L"/repos/ductruongvu23/remote-desk/releases/latest"), r);
    if (got && newer(r.tag, RD_VERSION) && latest_update().tag != r.tag) {
        {
            std::lock_guard g(g_updmu);
            g_rel = r;
        }
        logf("Có bản mới Remote Desk %s (đang dùng %s)", r.tag.c_str(), RD_VERSION);
    }
    return got;
}
static void check_now() {  // nút "Kiểm tra cập nhật"
    if (g_checking.exchange(true)) return;
    if (!check_update()) logf("Không hỏi được GitHub để kiểm tra cập nhật (mạng?)");
    else if (latest_update().tag.empty()) logf("Đang dùng bản mới nhất (%s)", RD_VERSION);
    g_checking = false;
}
static void update_loop() {
    if (!newer(RD_VERSION, "0")) return;  // bản tự build: không có số phiên bản để so
    auto next = Clock::now() + std::chrono::minutes(1);
    for (;; Sleep(60000)) {
        if (Clock::now() >= next) next = Clock::now() + (check_update() ? std::chrono::hours(6) : std::chrono::minutes(30));
        Release r = latest_update();
        bool idle;
        {
            std::lock_guard g(g_cmu);
            idle = !g_current;
        }
        // người ngồi ở đây đang điều khiển PC khác, iPhone hay đang mở hộp thoại (cửa sổ chính bị khoá): cài là tắt mất, để lần sau
        idle = idle && IsWindowEnabled(g_hwnd) && !FindWindowW(L"RemoteDeskView", nullptr) && !FindWindowW(L"RemoteDeskVnc", nullptr);
        if (!r.tag.empty() && g_autoupdate && idle && installed_copy()) update_now(r, true);
    }
}

static void client_thread(SOCKET s) {
    DWORD to = 10000;
    BOOL nd = TRUE;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char*)&to, sizeof to);  // client treo thì bỏ, không kẹt luồng hình
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nd, sizeof nd);
    // Bộ đệm gửi nhỏ cố định (Windows tự nới tới vài MB): mạng chậm thì hình không dồn hàng giây trong hàng đợi,
    // việc gửi bị chặn sớm và bitrate tự hạ. 256 KB vẫn đủ ~40 Mbps ở ping 50 ms.
    int sndbuf = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char*)&sndbuf, sizeof sndbuf);
    to = 15000;  // gọi tới rồi im (dò cổng, máy mất mạng) thì bỏ, không giữ luồng mãi; vào được phiên rồi thì run() nới ra
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    {
        Session ss(s);
        ss.run();
    }
    // đóng êm: closesocket ngay khi còn dữ liệu chưa đọc sẽ gửi RST và client mất tin nhắn cuối
    shutdown(s, SD_SEND);
    to = 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof to);
    char b[4096];
    while (recv(s, b, sizeof b, 0) > 0) {}
    closesocket(s);
}

static SOCKET listen_on(int port, bool loopback = g_test) {
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons((u_short)port), a.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(l, (sockaddr*)&a, sizeof a) || listen(l, 16)) { closesocket(l); return INVALID_SOCKET; }
    return l;
}

// TLS 1.3 (và 1.2 cho máy cũ) qua SCH_CREDENTIALS (Windows 10 1809+); SCHANNEL_CRED kiểu cũ không bật được TLS 1.3.
// Chỉ bộ mã mạnh (SCH_USE_STRONG_CRYPTO); khoá chứng chỉ là khoá CNG nên ký RSA-PSS được như TLS 1.3 đòi.
// cert = nullptr: phía máy khách, không để Windows tự kiểm chứng chỉ (PC kia dùng chứng chỉ tự ký, app ghim SHA-256).
static bool tls_cred(CredHandle& h, PCCERT_CONTEXT cert) {
    DWORD use = cert ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND;
    DWORD flags = SCH_USE_STRONG_CRYPTO | (cert ? 0 : SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS);
    TLS_PARAMETERS tp{};
    tp.grbitDisabledProtocols = ~(DWORD)(cert ? SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_3_SERVER : SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT);
    SCH_CREDENTIALS sc{};
    sc.dwVersion = SCH_CREDENTIALS_VERSION, sc.dwFlags = flags;
    sc.cCreds = cert ? 1 : 0, sc.paCred = cert ? &cert : nullptr;
    sc.cTlsParameters = 1, sc.pTlsParameters = &tp;
    if (AcquireCredentialsHandleW(nullptr, (LPWSTR)UNISP_NAME_W, use, nullptr, &sc, nullptr, nullptr, &h, nullptr) == SEC_E_OK) return true;
    SCHANNEL_CRED old{};  // Windows cũ hơn: TLS 1.2
    old.dwVersion = SCHANNEL_CRED_VERSION, old.dwFlags = flags;
    old.cCreds = cert ? 1 : 0, old.paCred = cert ? &cert : nullptr;
    old.grbitEnabledProtocols = cert ? SP_PROT_TLS1_2_SERVER : SP_PROT_TLS1_2_CLIENT;
    return AcquireCredentialsHandleW(nullptr, (LPWSTR)UNISP_NAME_W, use, nullptr, &old, nullptr, nullptr, &h, nullptr) == SEC_E_OK;
}
static bool setup_tls(const std::wstring& cn, bool& created) {
    std::vector<string> ips;  // chạy thử: để trống, không bao giờ làm lại chứng chỉ thật
    if (!g_test) {  // không tính card ảo (WSL, Hyper-V) và địa chỉ tự đặt 169.254: mỗi lần khởi động một khác
        ips = {"127.0.0.1"};
        for (auto& ip : reachable_ips()) if (!ip.starts_with("169.254.")) ips.push_back(ip);
    }
    g_cert = ensure_cert(cn, ips, created);
    return g_cert && tls_cred(g_cred, g_cert) && tls_cred(g_ccred, nullptr);
}

// ======================= Giao diện Windows, có bản tối =======================
// Mỗi PC là một màn hình mang hình nền của nó. Tên trang nằm một hàng trên cùng; các hàng ngăn nhau bằng vạch mảnh, không đóng khung.
// Theo chế độ sáng/tối của Windows (App mode) và tự đổi khi người dùng đổi.
enum { ID_ACCOUNT = 101, ID_KICK, ID_FORGET, ID_ACC_SAVE, ID_ACC_CANCEL, ID_PAIR, ID_DDNS, ID_SEND, ID_RECVDIR, ID_UPDATE, ID_VNC,
       ID_ACC_EDIT = 120, ID_PCADD = 130, ID_VROT, ID_VFULL, ID_VGAME, ID_VQUAL, ID_VCLOSE, ID_VSOUND,  // ID_V*: cửa sổ điều khiển PC khác
       ID_SEG = 200, ID_NAV = 300, ID_PCGO = 400, ID_PCDEL = 420 };  // phân đoạn: ID_SEG + nhóm*10 + vị trí; trang: ID_NAV + trang; PC: + hàng
static DNS_SERVICE_REGISTER_REQUEST g_reg{};

static std::wstring wide(const string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}
// ======================= Điều khiển iPhone qua TrollVNC (RFB): phần lõi =======================
// TrollVNC chạy trên iPhone đã jailbreak (LibVNCServer 0.9.15, cổng 5901, quảng bá _rfb._tcp qua Bonjour).
// Xin mã hoá Tight + JPEG: đo trên iPhone 11 Pro Max qua Wi‑Fi được ~25 khung/s toàn màn (112 KB/khung); chỉ zlib thì
// ~2,6 khung/s. Chuột trái = chạm, chuột phải = nút Home, chuột giữa = nút nguồn (quy ước của TrollVNC).
using ReadFn = std::function<bool(void*, size_t)>;

// Độ dài kiểu "compact" của Tight: 1–3 byte, mỗi byte 7 bit (byte thứ ba đủ 8 bit).
static bool tight_len(const ReadFn& rd, uint32_t& n) {
    n = 0;
    for (int i = 0; i < 3; i++) {
        uint8_t b;
        if (!rd(&b, 1)) return false;
        n |= (uint32_t)(i < 2 ? b & 0x7F : b) << (7 * i);
        if (i < 2 && !(b & 0x80)) break;
    }
    return true;
}

// Giải mã Tight. Bốn luồng zlib dùng tiếp suốt phiên (máy chủ chỉ reset khi báo), ô ảnh chụp/game là JPEG.
struct Tight {
    z_stream zs[4]{};
    bool live[4]{};
    ComPtr<IWICImagingFactory> wic;
    ~Tight() {
        for (int i = 0; i < 4; i++) if (live[i]) inflateEnd(&zs[i]);
    }
    bool unzip(int id, const std::vector<uint8_t>& in, uint8_t* out, size_t size) {
        z_stream& z = zs[id];
        if (!live[id]) {
            z = {};
            if (inflateInit(&z) != Z_OK) return false;
            live[id] = true;
        }
        z.next_in = (Bytef*)in.data(), z.avail_in = (uInt)in.size();
        size_t got = 0;
        while (z.avail_in) {  // sau dữ liệu còn dấu đồng bộ (00 00 FF FF): phải đọc hết nhưng không được ra thêm byte nào
            uint8_t sink;
            bool full = got == size;
            z.next_out = full ? &sink : out + got, z.avail_out = full ? 1 : (uInt)(size - got);
            uInt before = z.avail_out;
            int r = inflate(&z, Z_SYNC_FLUSH);
            if (full && z.avail_out != before) return false;
            got += before - z.avail_out;
            if (r == Z_STREAM_END || r == Z_BUF_ERROR) break;
            if (r != Z_OK) return false;
        }
        return got == size;
    }
    bool jpeg(const std::vector<uint8_t>& j, int w, int h, uint32_t* out) {
        if (!wic && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        ComPtr<IWICFormatConverter> cv;
        UINT fw = 0, fh = 0;
        return SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)j.data(), (DWORD)j.size())) &&
               SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
               SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&fw, &fh)) && (int)fw == w && (int)fh == h &&
               SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
               SUCCEEDED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                        WICBitmapPaletteTypeCustom)) &&
               SUCCEEDED(cv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE*)out));
    }
    // Một ô w×h ra out (BGRX). Điểm ảnh 3 byte theo thứ tự R, G, B (định dạng 32 bit, sâu 24 bit).
    bool rect(const ReadFn& rd, int w, int h, std::vector<uint32_t>& out) {
        auto px = [](const uint8_t* p) { return 0xFF000000u | p[0] << 16 | p[1] << 8 | p[2]; };
        uint8_t cc;
        if (!rd(&cc, 1)) return false;
        for (int i = 0; i < 4; i++)
            if ((cc >> i & 1) && live[i]) inflateEnd(&zs[i]), live[i] = false;
        cc >>= 4;
        out.assign((size_t)w * h, 0);
        uint32_t n;
        if (cc == 8) {  // cả ô một màu
            uint8_t c[3];
            if (!rd(c, 3)) return false;
            std::fill(out.begin(), out.end(), px(c));
            return true;
        }
        if (cc == 9) {
            if (!tight_len(rd, n) || n > (32u << 20)) return false;
            std::vector<uint8_t> j(n);
            return rd(j.data(), n) && jpeg(j, w, h, out.data());
        }
        if (cc > 9) return false;  // 0x0A là PNG của TightPNG: không xin
        uint8_t filter = 0;
        if ((cc & 4) && !rd(&filter, 1)) return false;
        std::vector<uint32_t> pal;
        int bits = 24;
        if (filter == 1) {
            uint8_t k;
            if (!rd(&k, 1)) return false;
            std::vector<uint8_t> p((k + 1) * 3);
            if (!rd(p.data(), p.size())) return false;
            for (size_t i = 0; i < p.size(); i += 3) pal.push_back(px(&p[i]));
            bits = pal.size() == 2 ? 1 : 8;
        } else if (filter > 2) {
            return false;
        }
        size_t row = bits == 24 ? (size_t)w * 3 : ((size_t)w * bits + 7) / 8, size = row * h;
        std::vector<uint8_t> d(size);
        if (size < 12) {  // dưới 12 byte thì gửi thẳng, không nén
            if (!rd(d.data(), size)) return false;
        } else {
            if (!tight_len(rd, n) || n > (32u << 20)) return false;
            std::vector<uint8_t> z(n);
            if (!rd(z.data(), n) || !unzip(cc & 3, z, d.data(), size)) return false;
        }
        if (filter == 1) {
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    size_t i = bits == 1 ? d[y * row + x / 8] >> (7 - x % 8) & 1 : d[y * row + x];
                    if (i >= pal.size()) return false;
                    out[(size_t)y * w + x] = pal[i];
                }
        } else if (filter == 2) {  // gradient: mỗi điểm = dự đoán (trái + trên − trên trái, kẹp 0..255) + phần dư
            std::vector<uint8_t> prev((size_t)w * 3, 0), cur((size_t)w * 3);
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++)
                    for (int c = 0; c < 3; c++) {
                        int est = x ? std::clamp(prev[x * 3 + c] + cur[(x - 1) * 3 + c] - prev[(x - 1) * 3 + c], 0, 255) : prev[c];
                        cur[x * 3 + c] = (uint8_t)(est + d[y * row + x * 3 + c]);
                    }
                for (int x = 0; x < w; x++) out[(size_t)y * w + x] = px(&cur[x * 3]);
                prev.swap(cur);
            }
        } else {
            for (size_t i = 0; i < (size_t)w * h; i++) out[i] = px(&d[i * 3]);
        }
        return true;
    }
};

// Xác thực VNC cổ điển: mã DES 16 byte thử thách bằng mật khẩu (tối đa 8 ký tự, mỗi byte đảo thứ tự bit).
static bool vnc_auth(const string& pass, const uint8_t ch[16], uint8_t out[16]) {
    uint8_t key[8] = {};
    for (size_t i = 0; i < 8 && i < pass.size(); i++)
        for (int b = 0; b < 8; b++) key[i] |= ((uint8_t)pass[i] >> b & 1) << (7 - b);
    BCRYPT_ALG_HANDLE a;
    BCRYPT_KEY_HANDLE k;
    ULONG n = 0;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_DES_ALGORITHM, nullptr, 0)) return false;
    bool ok = !BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof BCRYPT_CHAIN_MODE_ECB, 0) &&
              !BCryptGenerateSymmetricKey(a, &k, nullptr, 0, key, 8, 0);
    if (ok) {
        ok = !BCryptEncrypt(k, (PUCHAR)ch, 16, nullptr, nullptr, 0, out, 16, &n, 0) && n == 16;
        BCryptDestroyKey(k);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

// Phím PC -> keysym X11. Chữ gửi dạng thường, Shift gửi riêng như phím thật: TrollVNC đổi keysym ra phím HID gốc
// (':' thành phím ';'), không tự thêm Shift. Ctrl -> Command để Ctrl+C/V/A trên PC thành ⌘C/V/A trên iPhone.
static uint32_t vnc_keysym(UINT vk) {
    if ((vk >= '0' && vk <= '9') || vk == VK_SPACE) return vk;
    if (vk >= 'A' && vk <= 'Z') return vk + 32;
    if (vk >= VK_F1 && vk <= VK_F24) return 0xFFBE + (vk - VK_F1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return '0' + (vk - VK_NUMPAD0);
    switch (vk) {
    case VK_BACK: return 0xFF08;
    case VK_TAB: return 0xFF09;
    case VK_RETURN: return 0xFF0D;
    case VK_ESCAPE: return 0xFF1B;
    case VK_DELETE: return 0xFFFF;
    case VK_INSERT: return 0xFF63;
    case VK_HOME: return 0xFF50;
    case VK_END: return 0xFF57;
    case VK_PRIOR: return 0xFF55;
    case VK_NEXT: return 0xFF56;
    case VK_LEFT: return 0xFF51;
    case VK_UP: return 0xFF52;
    case VK_RIGHT: return 0xFF53;
    case VK_DOWN: return 0xFF54;
    case VK_SHIFT: return 0xFFE1;
    case VK_CONTROL: return 0xFFEB;  // Super = Command
    case VK_MENU: return 0xFFE9;     // Alt = Option
    case VK_CAPITAL: return 0xFFE5;
    case VK_OEM_1: return ';';
    case VK_OEM_PLUS: return '=';
    case VK_OEM_COMMA: return ',';
    case VK_OEM_MINUS: return '-';
    case VK_OEM_PERIOD: return '.';
    case VK_OEM_2: return '/';
    case VK_OEM_3: return '`';
    case VK_OEM_4: return '[';
    case VK_OEM_5: return '\\';
    case VK_OEM_6: return ']';
    case VK_OEM_7: return '\'';
    }
    return 0;
}

// Tìm iPhone đang bật TrollVNC trong mạng nhà (Bonjour _rfb._tcp), để không phải gõ IP. Giữ kết quả mới nhất.
static std::mutex g_rfbmu;
static string g_rfb_addr, g_rfb_name;
static VOID WINAPI rfb_resolved(DWORD st, PVOID, PDNS_SERVICE_INSTANCE in) {
    if (!st && in && in->ip4Address) {
        char b[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, in->ip4Address, b, sizeof b);
        string name = in->pszInstanceName ? utf8(in->pszInstanceName) : "iPhone";
        name = name.substr(0, name.find("._rfb."));
        std::lock_guard g(g_rfbmu);  // máy khác cũng quảng bá VNC (Mac bật Chia sẻ màn hình...): ưu tiên tên TrollVNC
        if (name.find("TrollVNC") != string::npos || g_rfb_name.find("TrollVNC") == string::npos)
            g_rfb_addr = string(b) + ":" + std::to_string(in->wPort), g_rfb_name = name;
    }
    if (in) DnsServiceFreeInstance(in);
}
// PC khác trong mạng đang mở Remote Desk: tên máy -> địa chỉ (lưới Máy khác ở trang Máy tính). Bỏ chính máy này.
static std::mutex g_pcmu;
static std::map<string, string> g_lan;
static string mdns_label(const wchar_t* inst, const char* svc) {  // "TÊN-MÁY._remotedesk._tcp.local" -> "TÊN-MÁY"
    string n = inst ? utf8(inst) : "";
    return n.substr(0, n.find(svc));
}
static VOID WINAPI pc_resolved(DWORD st, PVOID, PDNS_SERVICE_INSTANCE in) {
    if (!st && in && in->ip4Address) {
        char b[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, in->ip4Address, b, sizeof b);
        string n = mdns_label(in->pszInstanceName, "._remotedesk.");
        std::lock_guard g(g_pcmu);
        if (!n.empty() && _stricmp(n.c_str(), pc_name().c_str())) g_lan[n] = string(b) + ":" + std::to_string(in->wPort);
    }
    if (in) DnsServiceFreeInstance(in);
}
static VOID WINAPI mdns_found(DWORD st, PVOID resolved, PDNS_RECORD r) {  // resolved: hàm nhận kết quả phân giải
    for (auto p = (PDNS_RECORDW)r; !st && p; p = p->pNext) {  // API này luôn trả chuỗi Unicode
        if (p->wType != DNS_TYPE_PTR) continue;
        if (!p->dwTtl) {  // TTL 0 là dịch vụ vừa tắt
            std::lock_guard g(g_pcmu);
            g_lan.erase(mdns_label(p->Data.PTR.pNameHost, "._remotedesk."));
            continue;
        }
        // shortcut: yêu cầu phân giải không giải phóng (vài chục byte mỗi lần thấy một máy), đủ cho app chạy cả ngày
        struct Rq { DNS_SERVICE_RESOLVE_REQUEST q; DNS_SERVICE_CANCEL c; };
        auto* rq = new Rq{{DNS_QUERY_REQUEST_VERSION1, 0, _wcsdup(p->Data.PTR.pNameHost), (PDNS_SERVICE_RESOLVE_COMPLETE)resolved, nullptr}, {}};
        DnsServiceResolve(&rq->q, &rq->c);
    }
    if (r) DnsRecordListFree(r, DnsFreeRecordList);
}
static void mdns_browse(const wchar_t* svc, PDNS_SERVICE_RESOLVE_COMPLETE resolved, const char* fail) {
    struct Bq { DNS_SERVICE_BROWSE_REQUEST q{}; DNS_SERVICE_CANCEL c{}; };
    auto* b = new Bq;  // dò suốt đời app
    b->q.Version = DNS_QUERY_REQUEST_VERSION1, b->q.QueryName = svc, b->q.pBrowseCallback = mdns_found, b->q.pQueryContext = (PVOID)resolved;
    if (DnsServiceBrowse(&b->q, &b->c) != DNS_REQUEST_PENDING) logf("%s", fail);
}

// Mật khẩu VNC lưu bằng DPAPI (chỉ tài khoản Windows này giải được), không để chữ rõ trong remote_settings.ini.
static string dpapi(const string& s, bool protect) {
    DATA_BLOB in{(DWORD)s.size(), (BYTE*)s.data()}, out{};
    if (s.empty() || !(protect ? CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)
                               : CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)))
        return "";
    string r((char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return r;
}
static string unhex(const string& h) {
    string r;
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        if (!isxdigit((unsigned char)h[i]) || !isxdigit((unsigned char)h[i + 1])) return "";  // file cài đặt bị sửa hỏng
        r += (char)std::stoi(h.substr(i, 2), nullptr, 16);
    }
    return r;
}
static string g_vnc_addr, g_vnc_pass;  // iPhone (TrollVNC) dùng lần trước

static std::wstring ini_path() { return g_dir + L"\\remote_settings.ini"; }
static int pick(const int* v, int n, int x, int def) {
    for (int i = 0; i < n; i++) if (v[i] == x) return i;
    return def;
}
static void load_settings() {
    auto ini = ini_path();
    auto rd = [&](const wchar_t* k, int grp, int def) {
        int v = GetPrivateProfileIntW(L"stream", k, def, ini.c_str());
        return quality_ok(grp, v) ? v : def;
    };
    g_width = rd(L"width", 0, 1920), g_fps = rd(L"fps", 1, 60), g_mbps = rd(L"mbps", 2, 20);
    g_hevc = GetPrivateProfileIntW(L"stream", L"hevc", 1, ini.c_str()) != 0;
    g_disp = std::clamp((int)GetPrivateProfileIntW(L"stream", L"display", 0, ini.c_str()), 0, 2);
    g_autoupdate = GetPrivateProfileIntW(L"app", L"autoupdate", 1, ini.c_str()) != 0;  // 0: chỉ báo, không tự cài
    g_remote = GetPrivateProfileIntW(L"net", L"remote", 0, ini.c_str()) != 0;
    g_sound = GetPrivateProfileIntW(L"view", L"sound", 1, ini.c_str()) != 0;
    g_clip = GetPrivateProfileIntW(L"view", L"clip", 1, ini.c_str()) != 0;
    g_arrow = GetPrivateProfileIntW(L"view", L"arrow", 0, ini.c_str()) != 0;
    wchar_t b[300];
    GetPrivateProfileStringW(L"net", L"ddns", L"", b, 300, ini.c_str());
    g_ddns = ddns_norm(utf8(b));
    GetPrivateProfileStringW(L"net", L"ddns_token", L"", b, 300, ini.c_str());
    g_ddns_token = trim(utf8(b));
    GetPrivateProfileStringW(L"vnc", L"addr", L"", b, 300, ini.c_str());
    g_vnc_addr = trim(utf8(b));
    wchar_t pb[2048];  // mật khẩu đã mã hoá DPAPI, dạng hex
    GetPrivateProfileStringW(L"vnc", L"pass", L"", pb, 2048, ini.c_str());
    g_vnc_pass = dpapi(unhex(utf8(pb)), false);
}
static void save_settings() {
    auto ini = ini_path();
    WritePrivateProfileStringW(L"stream", L"width", std::to_wstring(g_width).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"stream", L"fps", std::to_wstring(g_fps).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"stream", L"mbps", std::to_wstring(g_mbps).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"stream", L"hevc", g_hevc ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"stream", L"display", std::to_wstring(g_disp).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"net", L"remote", g_remote ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"view", L"sound", g_sound ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"view", L"clip", g_clip ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"view", L"arrow", g_arrow ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"vnc", L"addr", wide(g_vnc_addr).c_str(), ini.c_str());
    string vp = dpapi(g_vnc_pass, true);
    WritePrivateProfileStringW(L"vnc", L"pass", wide(hexs((const uint8_t*)vp.data(), vp.size())).c_str(), ini.c_str());
    std::lock_guard g(g_ddnsmu);
    WritePrivateProfileStringW(L"net", L"ddns", wide(g_ddns).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"net", L"ddns_token", wide(g_ddns_token).c_str(), ini.c_str());
}

// Quảng bá _remotedesk._tcp qua mDNS (API có sẵn từ Windows 10 1809) để app iPhone tự thấy PC.
static VOID WINAPI mdns_done(DWORD status, PVOID, PDNS_SERVICE_INSTANCE inst) {
    if (status) logf("Không quảng bá được trên mạng LAN (mã %lu); trên iPhone hãy nhập IP bằng tay", status);
    else logf("Đã quảng bá PC trên mạng LAN (mDNS)");
    if (inst) DnsServiceFreeInstance(inst);
}
static void mdns_register() {
    std::wstring comp = wide(pc_name()), inst = comp + L"._remotedesk._tcp.local", host = comp + L".local";
    IP4_ADDRESS ip = 0;
    for (auto& s : reachable_ips()) if (!ip) inet_pton(AF_INET, s.c_str(), &ip);  // mDNS chỉ có trong LAN: ưu tiên IP LAN
    PCWSTR keys[] = {L"v"}, vals[] = {L"1"};
    g_reg.Version = DNS_QUERY_REQUEST_VERSION1;
    g_reg.pServiceInstance = DnsServiceConstructInstance(inst.c_str(), host.c_str(), ip ? &ip : nullptr, nullptr,
                                                         (WORD)g_port, 0, 0, 1, keys, vals);
    g_reg.pRegisterCompletionCallback = mdns_done;
    if (!g_reg.pServiceInstance || DnsServiceRegister(&g_reg, nullptr) != DNS_REQUEST_PENDING)
        logf("Không quảng bá được trên mạng LAN; trên iPhone hãy nhập IP bằng tay");
}

// ---- Màu: mặt bàn xám nhạt (bản tối: xám đậm), màn hình viền đen, một màu xanh cho việc chính ----
// R_BTN: nền nút phụ và ô nhập; R_HOT: nút đang có chuột; R_TRACK, R_SEGON: rãnh phân đoạn và mức đang chọn; R_BEZEL: viền màn hình
enum Role { R_CANVAS, R_BTN, R_HOT, R_HAIR, R_TRACK, R_SEGON, R_INK, R_SLATE, R_STEEL, R_BLUE, R_ORANGE, R_GREEN, R_BEZEL, R_COUNT };
static const COLORREF LIGHT[R_COUNT] = {RGB(234, 237, 240), RGB(255, 255, 255), RGB(244, 246, 248), RGB(210, 216, 222), RGB(219, 224, 229),
                                        RGB(255, 255, 255), RGB(20, 24, 28),    RGB(89, 99, 109),   RGB(139, 148, 157), RGB(10, 102, 216),
                                        RGB(168, 63, 0),    RGB(31, 157, 87),   RGB(26, 29, 33)};
static const COLORREF DARK[R_COUNT] = {RGB(30, 34, 38),    RGB(48, 54, 60),  RGB(59, 66, 73),    RGB(54, 60, 67),    RGB(42, 47, 53),
                                       RGB(75, 83, 91),    RGB(241, 243, 245), RGB(155, 165, 175), RGB(106, 114, 122), RGB(47, 134, 246),
                                       RGB(255, 179, 92),  RGB(58, 208, 126), RGB(5, 6, 7)};
static const COLORREF* P = LIGHT;
static HBRUSH g_brush[R_COUNT];
static bool g_dark;

enum Font { F_HEAD, F_SECTION, F_NAV, F_NAVON, F_BODY, F_STRONG, F_SMALL, F_CAPTION, F_ICON, F_ICONL, F_COUNT };
static HFONT g_font[F_COUNT];

// Bố cục theo 96 DPI: hàng tên trang ở trên, dưới là trang đang chọn. Trang đầu: PC này bên trái, lưới máy khác bên phải.
constexpr int WIN_W = 880, WIN_H = 514, X0 = 28, X1 = 852, Y0 = 64, BTN_W = 140, SEG_H = 32;
constexpr int SCR_W = 448, SCR_H = 292, GRID_X = 510;
constexpr int PC_SHOW = 8;  // shortcut: hiện tối đa 8 PC; nhiều hơn thì cần lưới cuộn
enum Page { PG_HOME, PG_DEVICES, PG_PICTURE, PG_FILES, PG_MORE };
constexpr int PG_COUNT = PG_MORE + 1;
static const wchar_t* const NAV[PG_COUNT] = {L"Máy tính", L"Thiết bị", L"Hình ảnh", L"Chuyển file", L"Khác"};
struct Rule { int page, y, h, rows; bool dashed; };  // vạch ngăn giữa các hàng của một nhóm; dashed: khung nét đứt vùng thả file
struct Ctl { HWND h; int x, y, w, h_; Font font; Role fg, bg; HWND parent; int page; bool off; };  // fg = R_BLUE: nút chính
struct Seg { HWND h; int grp, idx, n, x, w, y, page; HWND parent; std::wstring text; };  // rãnh của cả nhóm: x, w, y theo 96 DPI
static std::vector<Rule> g_rules;
static std::vector<Ctl> g_ctls;
static std::vector<Seg> g_segs;
static int g_page, g_mkpage = -1;  // trang đang xem; trang của điều khiển đang dựng (-1: luôn hiện: tên trang, hộp thoại)
static HWND h_state, h_pair, h_kick, h_new, h_acct, h_accbtn, h_devs, h_forget, h_upd, h_log, h_net, h_ddns, h_send, h_sendhint, h_vncname, h_vnc;
static HWND g_hot;  // nút đang có chuột ở trên
static HWND g_dlg, h_dlgerr;  // hộp tạo/đổi tài khoản, tên miền, mã QR
static void (*g_dlg_save)(HWND);  // nút Lưu / phím Enter của hộp có ô nhập
static std::vector<HWND> g_dlg_edits;
static std::vector<std::pair<std::wstring, std::wstring>> g_stat;  // đang có người điều khiển: số và tên, hiện trên hình của PC này

static int S(int v) { return MulDiv(v, GetDpiForWindow(g_hwnd), 96); }
static Gdiplus::Color gc(COLORREF c) { return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c)); }
static COLORREF mix(COLORREF a, COLORREF b, int pct) {  // a pha pct% màu b
    auto m = [pct](int x, int y) { return x + (y - x) * pct / 100; };
    return RGB(m(GetRValue(a), GetRValue(b)), m(GetGValue(a), GetGValue(b)), m(GetBValue(a), GetBValue(b)));
}
static void round_path(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float r) {
    float d = std::min({r * 2, w, h});
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}
static void rrect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, COLORREF fill, COLORREF line = CLR_INVALID,
                  float lw = 1, bool dash = false) {
    Gdiplus::GraphicsPath p;
    round_path(p, x, y, w, h, r);
    if (fill != CLR_INVALID) {
        Gdiplus::SolidBrush b(gc(fill));
        g.FillPath(&b, &p);
    }
    if (line != CLR_INVALID) {
        Gdiplus::Pen pen(gc(line), lw);
        if (dash) pen.SetDashStyle(Gdiplus::DashStyleDash);
        g.DrawPath(&pen, &p);
    }
}

// ---- Một PC vẽ thành màn hình ----
#define WM_APP_WALL (WM_APP + 6)  // có hình nền mới: lParam là string* SHA-256 chứng chỉ của PC, null là máy này
struct Wall { Pic src, shown; bool tried = false, dim = false, shade = false; };  // shown: bản đã cắt vừa khung đang vẽ
static std::map<string, Wall> g_walls;  // khoá: SHA-256 chứng chỉ của PC, "" là máy này, "?..." là PC chưa đăng nhập; chỉ luồng giao diện dùng
static std::wstring wall_file(const string& cert) { return g_dir + L"\\hinh_nen\\" + wide(cert.substr(0, 16)) + L".jpg"; }
static Wall& wall_of(const string& key) {
    Wall& w = g_walls[key];
    if (!w.tried && key.size() == 64) w.src = pic_decode(read_file(wall_file(key)));
    w.tried = true;
    return w;
}
static void wall_load() {  // hình nền máy này: đọc ở luồng riêng vì ảnh 4K mất vài trăm ms
    go([] { wall_jpeg(), PostMessageW(g_hwnd, WM_APP_WALL, 0, 0); });
}
static COLORREF hsb(double h, double s, double v) {
    auto f = [&](int n) { double k = fmod(n + h / 60, 6); return (int)(255 * (v - v * s * std::clamp(std::min(k, 4 - k), 0.0, 1.0))); };
    return RGB(f(5), f(3), f(1));
}
static int name_hue(const string& name) {  // chưa có hình nền: mỗi tên máy một màu, giống nhau trên PC, TV và iPhone
    uint32_t h = 0;
    for (unsigned char c : name) h = h * 31 + c;
    return h % 360;
}
static void draw_screen(Gdiplus::Graphics& g, Wall& wl, const string& name, int x, int y, int w, int h, bool big, bool on, COLORREF bezel, bool shade = false) {
    int pad = S(big ? 7 : 5), iw = w - 2 * pad, ih = h - pad - S(big ? 14 : 11);
    rrect(g, (float)x, (float)y, (float)w, (float)h, (float)S(big ? 12 : 9), bezel);
    if (!wl.shown || (int)wl.shown->GetWidth() != iw || (int)wl.shown->GetHeight() != ih || wl.dim == on || wl.shade != shade) {
        Pic src = wl.src;
        if (!src) {
            src = std::make_shared<Gdiplus::Bitmap>(std::max(1, iw), std::max(1, ih), PixelFormat32bppPARGB);
            Gdiplus::Graphics pg(src.get());
            int hue = name_hue(name);
            Gdiplus::LinearGradientBrush b(Gdiplus::Point(0, -1), Gdiplus::Point(0, ih), gc(hsb(hue, .45, .62)), gc(hsb(hue + 25, .55, .30)));
            pg.FillRectangle(&b, 0, 0, iw, ih);
        }
        wl.shown = pic_fit(*src, iw, ih, !on, shade), wl.dim = !on, wl.shade = shade;
    }
    Gdiplus::TextureBrush tb(wl.shown.get(), Gdiplus::WrapModeClamp);
    tb.TranslateTransform((float)(x + pad), (float)(y + pad));
    Gdiplus::GraphicsPath p;
    round_path(p, (float)(x + pad), (float)(y + pad), (float)iw, (float)ih, (float)S(big ? 6 : 4));
    g.FillPath(&tb, &p);
    int lw = S(big ? 18 : 12), lh = S(big ? 4 : 3);  // đèn nguồn
    rrect(g, (float)(x + w - 2 * lw), (float)(y + h - lh - S(big ? 5 : 4)), (float)lw, (float)lh, lh / 2.f, on ? P[R_GREEN] : RGB(106, 114, 122));
}

static int g_force_theme = -1;  // --theme light|dark; mặc định theo Windows
static bool system_dark() {
    if (g_force_theme >= 0) return g_force_theme;
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}
static HWND view_hwnd();  // cửa sổ điều khiển PC khác đang mở
static HWND g_panel;      // bảng Chất lượng của cửa sổ đó
static void apply_theme() {
    g_dark = system_dark();
    P = g_dark ? DARK : LIGHT;
    for (int i = 0; i < R_COUNT; i++) {
        if (g_brush[i]) DeleteObject(g_brush[i]);
        g_brush[i] = CreateSolidBrush(P[i]);
    }
    if (h_log) SetWindowTheme(h_log, g_dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);  // thanh cuộn tối theo nền
    BOOL dark = g_dark;
    COLORREF cap = P[R_CANVAS], txt = P[R_INK], border = P[R_HAIR];
    for (HWND w : {g_hwnd, g_dlg, view_hwnd(), g_panel}) {
        if (!w) continue;
        DwmSetWindowAttribute(w, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
        DwmSetWindowAttribute(w, DWMWA_CAPTION_COLOR, &cap, sizeof cap);  // thanh tiêu đề cùng màu nền (Windows 11)
        DwmSetWindowAttribute(w, DWMWA_TEXT_COLOR, &txt, sizeof txt);
        DwmSetWindowAttribute(w, DWMWA_BORDER_COLOR, &border, sizeof border);
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
}

static const wchar_t* icon_face() {  // Windows 11: Segoe Fluent Icons; Windows 10 chỉ có Segoe MDL2 Assets (cùng mã ký tự)
    static const wchar_t* face;
    if (!face) {
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy(lf.lfFaceName, L"Segoe Fluent Icons");
        bool found = false;
        HDC dc = GetDC(nullptr);
        EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { return *(bool*)p = true, 0; },
                            (LPARAM)&found, 0);
        ReleaseDC(nullptr, dc);
        face = found ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    }
    return face;
}
static SIZE text_size(const std::wstring& s, Font f, int w = 0) {  // điểm ảnh; w > 0: xuống dòng trong bề rộng này
    HDC dc = GetDC(nullptr);
    HGDIOBJ of = SelectObject(dc, g_font[f]);
    RECT r{0, 0, w, 0};
    DrawTextW(dc, s.c_str(), -1, &r, DT_CALCRECT | DT_NOPREFIX | (w ? DT_WORDBREAK : DT_SINGLELINE));
    SelectObject(dc, of);
    ReleaseDC(nullptr, dc);
    return {r.right, r.bottom};
}
static void layout() {
    auto mk = [](const wchar_t* face, int px, int weight) {
        return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    };
    for (HFONT& f : g_font) if (f) DeleteObject(f), f = nullptr;
    const wchar_t *disp = L"Segoe UI Variable Display", *text = L"Segoe UI Variable Text";
    g_font[F_HEAD] = mk(disp, 23, FW_SEMIBOLD), g_font[F_SECTION] = mk(disp, 16, FW_SEMIBOLD);
    g_font[F_NAV] = mk(text, 15, FW_NORMAL), g_font[F_NAVON] = mk(text, 15, FW_SEMIBOLD);
    g_font[F_BODY] = mk(text, 14, FW_NORMAL), g_font[F_STRONG] = mk(text, 14, FW_SEMIBOLD);
    g_font[F_SMALL] = mk(text, 13, FW_NORMAL), g_font[F_CAPTION] = mk(text, 12, FW_NORMAL);
    g_font[F_ICON] = mk(icon_face(), 16, FW_NORMAL), g_font[F_ICONL] = mk(icon_face(), 34, FW_NORMAL);
    int nx = S(X0 - 13);  // tên trang nối nhau, mỗi tên chừa 13 hai bên
    for (auto& c : g_ctls) {
        int p = c.parent == g_hwnd ? GetDlgCtrlID(c.h) - ID_NAV : -1;
        if (p >= 0 && p < PG_COUNT) {
            int w = text_size(NAV[p], F_NAVON).cx + S(26);
            MoveWindow(c.h, nx, S(c.y), w, S(c.h_), TRUE), nx += w;
        } else MoveWindow(c.h, S(c.x), S(c.y), S(c.w), S(c.h_), TRUE);
        SendMessageW(c.h, WM_SETFONT, (WPARAM)g_font[c.font], TRUE);
    }
    for (auto& s : g_segs) {  // các phân đoạn khít nhau theo điểm ảnh, không hở
        int x0 = S(s.x), w = S(s.w), a = x0 + w * s.idx / s.n, b = x0 + w * (s.idx + 1) / s.n;
        MoveWindow(s.h, a, S(s.y), b - a, S(SEG_H), TRUE);
    }
}
static void place(HWND h, int x, int y, int w, int hh) {  // dời một điều khiển, nhớ cả cho lần đổi DPI sau
    for (auto& c : g_ctls)
        if (c.h == h && (c.x != x || c.y != y || c.w != w || c.h_ != hh)) c.x = x, c.y = y, c.w = w, c.h_ = hh, MoveWindow(h, S(x), S(y), S(w), S(hh), TRUE);
}

static bool pc_saved(int i);
static bool g_panel_shut;  // cú bấm này vừa làm bảng Chất lượng mất focus mà đóng: bấm nút là để đóng, đừng mở lại
static void press_focused() {  // phím Enter: bấm nút đang được chọn
    wchar_t cls[16] = L"";
    HWND f = GetFocus();
    if (f && GetClassNameW(f, cls, 16) && !wcscmp(cls, L"Button")) SendMessageW(f, BM_CLICK, 0, 0);
}
// Nút tự vẽ: vẽ lại khi chuột vào, ra. PC trong lưới: phím Delete để quên, bấm góc trên phải của hình (nút "…") mở menu.
static LRESULT CALLBACK hover_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND) return 1;  // draw_item tô kín cả nút; để Windows xoá nền trước thì nháy ô xám sáng
    if (msg == WM_MOUSEMOVE && g_hot != h) {
        if (g_hot) InvalidateRect(g_hot, nullptr, FALSE);
        g_hot = h;
        InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
    } else if (msg == WM_MOUSELEAVE && g_hot == h) {
        g_hot = nullptr;
        InvalidateRect(h, nullptr, FALSE);
    }
    if (msg == WM_LBUTTONDOWN && GetDlgCtrlID(h) == ID_VQUAL) g_panel_shut = g_panel;
    int pc = GetDlgCtrlID(h) - ID_PCGO;
    if (pc >= 0 && pc < PC_SHOW && msg == WM_KEYDOWN && wp == VK_DELETE) return PostMessageW(g_hwnd, WM_COMMAND, ID_PCDEL + pc, 0), 0;
    if (pc >= 0 && pc < PC_SHOW && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) {
        RECT r;
        GetClientRect(h, &r);
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        if (p.x > r.right - S(36) && p.y < S(28) && pc_saved(pc))
            return ClientToScreen(h, &p), SendMessageW(g_hwnd, WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y));
    }
    return DefSubclassProc(h, msg, wp, lp);
}
static HWND ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, Font f, Role fg, Role bg,
               HWND parent = nullptr) {
    if (!parent) parent = g_hwnd;
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, parent, (HMENU)(INT_PTR)id,
                             GetModuleHandleW(nullptr), nullptr);
    if (!wcscmp(cls, L"BUTTON") && (style & BS_TYPEMASK) == BS_OWNERDRAW) SetWindowSubclass(c, hover_proc, 1, 0);
    g_ctls.push_back({c, x, y, w, h, f, fg, bg, parent, parent == g_hwnd ? g_mkpage : -1, false});
    return c;
}
static HWND label(const wchar_t* text, int x, int y, int w, int h, Font f, Role fg, Role bg = R_CANVAS, DWORD style = SS_LEFT,
                  HWND parent = nullptr) {
    return ctl(L"STATIC", text, style | SS_NOPREFIX, x, y, w, h, 0, f, fg, bg, parent);
}
static HWND button(const wchar_t* text, int x, int y, int w, int id, Role fg = R_INK) {
    return ctl(L"BUTTON", text, WS_TABSTOP | BS_OWNERDRAW, x, y, w, 34, id, F_BODY, fg, R_CANVAS);
}
// Một hàng cao 54: tên, dòng phụ bên dưới (trả về để cập nhật); nút hoặc phân đoạn nằm bên phải.
static HWND row(int y, const wchar_t* name, const wchar_t* sub, HWND* title = nullptr) {
    HWND t = label(name, X0, y + 8, 560, 20, F_BODY, R_INK, R_CANVAS, SS_LEFT | SS_ENDELLIPSIS);
    if (title) *title = t;
    return label(sub, X0, y + 29, 640, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT | SS_ENDELLIPSIS);
}
static LRESULT ctl_color(WPARAM wp, LPARAM lp) {  // chữ tĩnh, ô nhập: màu theo vai trò, nền trùng nền phía sau
    for (auto& c : g_ctls)
        if (c.h == (HWND)lp) {
            SetTextColor((HDC)wp, P[c.fg == R_BLUE ? R_INK : c.fg]);
            SetBkColor((HDC)wp, P[c.bg]);
            return (LRESULT)g_brush[c.bg];
        }
    return 0;
}
static void set_text(HWND h, const std::wstring& s) {  // chỉ vẽ lại khi đổi, tránh nhấp nháy
    wchar_t cur[512];
    GetWindowTextW(h, cur, 512);
    if (s != cur) SetWindowTextW(h, s.c_str()), InvalidateRect(h, nullptr, TRUE);
}

// ---- Phân đoạn: các mức nằm khít nhau trên một rãnh, mức đang chọn nổi lên ----
static int g_sel[20];                                   // mức đang chọn của từng nhóm; -1: giá trị lẻ, không mức nào
static HWND g_segtitle[20];                             // tên nhóm: ghi giá trị lẻ khi không mức nào sáng
static const wchar_t* g_segname[20];
static std::wstring seg_text(const Seg& s) { return s.text + (g_sel[s.grp] == s.idx ? L", đang chọn" : L""); }  // cho trình đọc màn hình
static void segmented(int grp, const std::vector<std::wstring>& items, int x, int y, int w, HWND parent = nullptr) {
    if (!parent) parent = g_hwnd;
    for (int i = 0; i < (int)items.size(); i++) {
        Seg s{nullptr, grp, i, (int)items.size(), x, w, y, parent == g_hwnd ? g_mkpage : -1, parent, items[i]};
        s.h = CreateWindowExW(0, L"BUTTON", seg_text(s).c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0, parent,
                              (HMENU)(INT_PTR)(ID_SEG + grp * 10 + i), GetModuleHandleW(nullptr), nullptr);
        SetWindowSubclass(s.h, hover_proc, 1, 0);
        g_segs.push_back(s);
    }
}
static void set_sel(int grp, int idx, int value = -1, const wchar_t* unit = L"") {  // value: giá trị thật, để ghi khi là giá trị lẻ
    if (g_sel[grp] != idx) {
        g_sel[grp] = idx;
        for (auto& s : g_segs) if (s.grp == grp) SetWindowTextW(s.h, seg_text(s).c_str()), InvalidateRect(s.h, nullptr, FALSE);
    }
    if (g_segtitle[grp]) set_text(g_segtitle[grp], g_segname[grp] + (idx < 0 && value >= 0 ? L": " + std::to_wstring(value) + unit : std::wstring()));
}

static void apply_vis() {  // chỉ hiện điều khiển của trang đang xem
    auto put = [](HWND h, bool v) {
        if (((GetWindowLongW(h, GWL_STYLE) & WS_VISIBLE) != 0) != v) ShowWindow(h, v ? SW_SHOWNA : SW_HIDE);
    };
    for (auto& c : g_ctls) if (c.parent == g_hwnd) put(c.h, (c.page < 0 || c.page == g_page) && !c.off);
    for (auto& s : g_segs) if (s.parent == g_hwnd) put(s.h, s.page == g_page);
}
static void set_off(HWND h, bool off) {  // ẩn theo tình trạng (vd. nút Ngắt chỉ có khi đang phát)
    for (auto& c : g_ctls) if (c.h == h && c.off != off) c.off = off, apply_vis();
}
static void refresh_pcs();
static void show_page(int p) {
    g_page = p;
    if (p == PG_HOME) refresh_pcs();
    apply_vis();
    RedrawWindow(g_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// Nút tự vẽ: tên trang, một PC trong lưới, nút trên thanh công cụ của cửa sổ điều khiển, một mức phân đoạn, hoặc nút thường.
static void draw_pc(HDC m, int i, int w, int h, bool hot, bool down);
static void draw_tool(HDC m, int id, const wchar_t* t, int w, int h, bool hot, bool down);
static void draw_item(const DRAWITEMSTRUCT* d) {
    int w = d->rcItem.right, h = d->rcItem.bottom, id = (int)d->CtlID;
    bool down = d->itemState & ODS_SELECTED, off = d->itemState & ODS_DISABLED, hot = d->hwndItem == g_hot && !off;
    bool focus = (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT);  // vòng focus chỉ khi đi bằng bàn phím
    HDC m = CreateCompatibleDC(d->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d->hDC, w, h), old = (HBITMAP)SelectObject(m, bmp);
    RECT all{0, 0, w, h}, tr = all;
    FillRect(m, &all, g_brush[R_CANVAS]);
    SetBkMode(m, TRANSPARENT);
    HFONT of = (HFONT)SelectObject(m, g_font[F_BODY]);
    const UINT mid = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    wchar_t t[128];
    GetWindowTextW(d->hwndItem, t, 128);
    const Seg* s = nullptr;
    for (auto& x : g_segs) if (x.h == d->hwndItem) s = &x;
    if (s) {
        bool sel = g_sel[s->grp] == s->idx;
        {
            Gdiplus::Graphics g(m);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            RECT r;
            GetWindowRect(d->hwndItem, &r);
            MapWindowPoints(nullptr, s->parent, (POINT*)&r, 2);
            rrect(g, (float)(S(s->x) - r.left), 0, (float)S(s->w), (float)h, (float)S(7), P[R_TRACK]);  // rãnh của cả nhóm, toạ độ theo nút này
            if (sel || hot) rrect(g, (float)S(2), (float)S(2), (float)(w - S(4)), (float)(h - S(4)), (float)S(5), sel ? P[R_SEGON] : mix(P[R_TRACK], P[R_SEGON], 45));
            if (focus) rrect(g, 1, 1, w - 2.f, h - 2.f, (float)S(6), CLR_INVALID, P[R_BLUE], 2);
        }
        SelectObject(m, g_font[sel ? F_STRONG : F_BODY]);
        SetTextColor(m, P[R_INK]);
        DrawTextW(m, s->text.c_str(), -1, &tr, mid);
    } else if (id == ID_PCADD || (id >= ID_PCGO && id < ID_PCGO + PC_SHOW)) {
        draw_pc(m, id == ID_PCADD ? -1 : id - ID_PCGO, w, h, hot || focus, down);
    } else if (id >= ID_VROT && id <= ID_VSOUND) {
        draw_tool(m, id, t, w, h, hot || focus, down);
    } else if (id >= ID_NAV && id < ID_NAV + PG_COUNT) {
        bool cur = g_page == id - ID_NAV;
        SelectObject(m, g_font[cur ? F_NAVON : F_NAV]);
        SetTextColor(m, P[cur || hot || focus ? R_INK : R_SLATE]);
        tr.left = S(13), tr.bottom = S(42);  // canh trái: đổi trang thì chữ đậm lên chứ không nhảy chỗ
        DrawTextW(m, t, -1, &tr, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        RECT u{S(13), h - S(4), w - S(13), h - S(1)};
        if (cur || focus) FillRect(m, &u, g_brush[focus && !cur ? R_STEEL : R_BLUE]);  // gạch chân: trang đang xem
    } else {
        Role role = R_INK;
        for (auto& c : g_ctls) if (c.h == d->hwndItem) role = c.fg;
        bool primary = role == R_BLUE && !off, plain = id == ID_UPDATE && !primary;  // plain: chỉ có chữ
        if (plain) SelectObject(m, g_font[F_SMALL]);
        if (id == ID_UPDATE) tr.left = w - text_size(t, plain ? F_SMALL : F_BODY).cx - (plain ? 0 : S(30));  // sát mép phải cửa sổ
        if (!plain) {
            Gdiplus::Graphics g(m);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            COLORREF b = g_dark ? mix(P[R_BLUE], RGB(0, 0, 0), 14) : P[R_BLUE], white = RGB(255, 255, 255);  // bản tối: xanh đậm hơn cho chữ trắng dễ đọc
            float x = tr.left + .5f, ww = w - tr.left - 1.f, r = (float)S(7);
            if (primary) rrect(g, x, .5f, ww, h - 1.f, r, down ? mix(b, RGB(0, 0, 0), 20) : hot ? mix(b, white, 12) : b);
            else rrect(g, x, .5f, ww, h - 1.f, r, down ? P[R_TRACK] : P[hot ? R_HOT : off ? R_CANVAS : R_BTN], P[R_HAIR]);
            if (focus) rrect(g, x + 1.5f, 2, ww - 3, h - 4.f, r - 1.5f, CLR_INVALID, primary ? white : P[R_BLUE], 2);
        }
        SetTextColor(m, primary ? RGB(255, 255, 255) : P[off ? R_STEEL : plain && !hot && !focus ? R_SLATE : R_INK]);
        DrawTextW(m, t, -1, &tr, mid);
    }
    SelectObject(m, of);
    BitBlt(d->hDC, 0, 0, w, h, m, 0, 0, SRCCOPY);
    SelectObject(m, old);
    DeleteObject(bmp);
    DeleteDC(m);
}

// Vẽ cả cửa sổ vào ảnh đệm rồi chép một lần: không nhấp nháy.
template <class F> static void buffered_paint(HWND h, F draw) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT cr;
    GetClientRect(h, &cr);
    HDC m = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, cr.right, cr.bottom), old = (HBITMAP)SelectObject(m, bmp);
    FillRect(m, &cr, g_brush[R_CANVAS]);
    SetBkMode(m, TRANSPARENT);
    draw(m, cr);
    BitBlt(dc, 0, 0, cr.right, cr.bottom, m, 0, 0, SRCCOPY);
    SelectObject(m, old);
    DeleteObject(bmp);
    DeleteDC(m);
    EndPaint(h, &ps);
}
static void paint(HWND h) {
    buffered_paint(h, [](HDC m, RECT) {
        HGDIOBJ of = GetCurrentObject(m, OBJ_FONT);
        for (auto& c : g_rules)
            for (int i = 1; i < c.rows && c.page == g_page; i++) {
                int y = S(c.y + c.h * i / c.rows);
                RECT r{S(X0), y, S(X1), y + 1};
                FillRect(m, &r, g_brush[R_HAIR]);
            }
        {
            Gdiplus::Graphics g(m);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            for (auto& c : g_rules)
                if (c.dashed && c.page == g_page)
                    rrect(g, S(X0) + 1.f, S(c.y) + 1.f, S(X1 - X0) - 2.f, S(c.h) - 2.f, (float)S(12), CLR_INVALID, P[R_STEEL], 1.5f, true);
            if (g_page == PG_HOME) draw_screen(g, wall_of(""), pc_name(), S(X0), S(Y0), S(SCR_W), S(SCR_H), true, true, P[R_BEZEL], !g_stat.empty());
        }
        if (g_page == PG_HOME) {  // đang có người điều khiển: thông số nằm ngay trên hình
            int x = S(X0 + 23), y = S(Y0 + SCR_H - 72);
            SetTextColor(m, RGB(255, 255, 255));
            for (auto& [v, name] : g_stat) {
                int w = std::max(text_size(v, F_HEAD).cx, text_size(name, F_CAPTION).cx);
                RECT a{x, y, x + w + S(4), y + S(30)}, b{x, y + S(29), x + w + S(4), y + S(48)};
                SelectObject(m, g_font[F_HEAD]);
                DrawTextW(m, v.c_str(), -1, &a, DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(m, g_font[F_CAPTION]);
                DrawTextW(m, name.c_str(), -1, &b, DT_SINGLELINE | DT_NOPREFIX);
                x += w + S(26);
            }
        }
        if (g_page == PG_FILES) {  // mũi tên tải lên giữa vùng kéo thả
            SetTextColor(m, P[R_STEEL]);
            SelectObject(m, g_font[F_ICONL]);
            RECT r{S(X0), S(Y0 + 38), S(X1), S(Y0 + 88)};
            DrawTextW(m, L"\xE898", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        SelectObject(m, of);
    });
}

// Địa chỉ để nhập tay trên TV/trình duyệt (LAN trước). Tính một lần: IP nhà ít khi đổi khi app đang chạy.
static std::wstring lan_addr() {
    static std::wstring a = [] {
        auto ips = reachable_ips();
        for (auto& ip : ips) if (!is_tailscale(ip)) return wide(ip);
        return ips.empty() ? std::wstring(L"của PC") : wide(ips[0]);
    }();
    return a;
}

static std::wstring mbps_text(uint64_t bytes) {  // của một giây
    wchar_t b[24];
    swprintf(b, 24, L"%.1f", bytes * 8 / 1e6);
    if (wchar_t* p = wcschr(b, L'.')) *p = L',';
    return b;
}
static void refresh_status() {
    static uint64_t pf, pb;
    static Session* ps;
    bool acc = has_account(), live;
    std::wstring where;
    decltype(g_stat) st;
    {
        std::lock_guard g(g_cmu);
        live = g_current;
        if (live) {
            uint64_t f = g_current->frames, b = g_current->bytes;
            if (ps != g_current) pf = f, pb = b, ps = g_current;
            std::lock_guard g2(g_current->info_mu);
            const string &en = g_current->enc_name, &ip = g_current->peer;
            int lm = g_current->live_mbps;
            st.push_back({std::to_wstring(f - pf), L"khung/s"});
            st.push_back({mbps_text(b - pb), lm && lm < g_mbps ? L"Mbps, tự hạ còn " + std::to_wstring(lm) : L"Mbps"});
            std::wstring codec = en.find("HEVC") != string::npos || en.find("265") != string::npos ? L"HEVC" : L"H.264";
            for (const char* v : {"NVIDIA", "Intel", "AMD"}) if (en.find(v) != string::npos) codec += L", card " + wide(v);
            codec += g_current->udp_on() ? L", qua UDP" : L", qua TCP";
            if (g_current->vw) st.push_back({std::to_wstring(g_current->vw) + L"×" + std::to_wstring(g_current->vh), codec});
            where = L"Thiết bị ở " + wide(ip) + L" đang điều khiển" +
                    (is_tailscale(ip) ? L", qua Tailscale." : is_private(ip) ? L", trong mạng nhà." : L", từ Internet.");
            pf = f, pb = b;
        } else ps = nullptr;
    }
    if (st != g_stat) {
        g_stat = st;
        RECT r{S(X0), S(Y0), S(X0 + SCR_W), S(Y0 + SCR_H)};
        if (g_page == PG_HOME) InvalidateRect(g_hwnd, &r, FALSE);
    }
    std::wstring say = live ? where
                       : acc ? L"Sẵn sàng. Thiết bị khác vào bằng tài khoản " + wide(account_user()) + L", địa chỉ " + lan_addr() + L"."
                             : L"Tạo tài khoản để iPhone, TV, trình duyệt và PC khác đăng nhập vào máy này, hoặc ghép iPhone bằng mã QR.";
    set_text(h_state, say);
    int th = MulDiv(text_size(say, F_BODY, S(SCR_W)).cy, 96, GetDpiForWindow(g_hwnd)) + 1, by = 391 + th + 19;  // nút nằm ngay dưới dòng trạng thái, dài ngắn gì cũng vậy
    place(h_state, X0, 391, SCR_W, th);
    place(h_new, X0, by, 130, 36);
    place(h_pair, X0 + (acc ? 0 : 138), by, 196, 36);
    place(h_kick, X0, by, 124, 36);
    set_off(h_new, live || acc), set_off(h_pair, live), set_off(h_kick, !live);
    for (auto& c : g_ctls)  // chưa có tài khoản: nút tạo tô xanh, là việc cần làm trước
        if (c.h == h_pair && (c.fg == R_BLUE) != acc) c.fg = acc ? R_BLUE : R_INK, InvalidateRect(h_pair, nullptr, FALSE);
    EnableWindow(h_send, live);
    {
        std::lock_guard g(g_lastfmu);
        set_text(h_sendhint, !live ? L"Chỉ gửi được khi có iPhone hoặc PC đang điều khiển máy này." : !g_lastfile.empty() ? g_lastfile : L"File tới thẳng thiết bị đang điều khiển.");
    }
    set_text(h_acct, acc ? L"Tài khoản " + wide(account_user()) : L"Chưa có tài khoản");
    set_text(h_accbtn, acc ? L"Đổi tài khoản" : L"Tạo tài khoản");
    size_t n = device_count();
    set_text(h_devs, n ? std::to_wstring(n) + L" thiết bị vào thẳng, không phải nhập mật khẩu" : L"Chưa có thiết bị nào");
    EnableWindow(h_forget, n > 0);
    string net;
    {
        std::lock_guard g(g_igdmu);
        net = g_netstatus;
    }
    set_text(h_net, wide(net));
    Release up = latest_update();
    set_off(h_upd, !newer(RD_VERSION, "0"));  // bản tự build: không có gì để so
    for (auto& c : g_ctls) if (c.h == h_upd) c.fg = up.tag.empty() ? R_SLATE : R_BLUE;
    set_text(h_upd, g_updating ? L"Đang cập nhật…" : g_checking ? L"Đang kiểm tra…"
                    : up.tag.empty() ? L"Kiểm tra cập nhật" : L"Cập nhật lên " + wide(up.tag));
    string dn = ddns_name();
    set_text(h_ddns, dn.empty() ? L"Chưa đặt. Cần khi IP nhà hay đổi" : wide(dn));
    string rfb, rname;
    {
        std::lock_guard g(g_rfbmu);
        rfb = g_rfb_addr, rname = g_rfb_name;
    }
    if (g_page == PG_HOME) refresh_pcs();
    set_text(h_vncname, !rfb.empty() ? wide(rname) : !g_vnc_addr.empty() ? L"iPhone dùng lần trước" : L"Chưa thấy iPhone nào");
    set_text(h_vnc, !rfb.empty() ? wide(rfb) + L", có trong mạng này"
                    : !g_vnc_addr.empty() ? wide(g_vnc_addr) : L"Bật TrollVNC trên iPhone đã jailbreak, hoặc bấm Điều khiển để nhập IP");
}
static void append_logs() {
    std::vector<string> q;
    {
        std::lock_guard g(g_logmu);
        q.swap(g_logq);
    }
    for (auto& s : q) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t ts[16];
        swprintf(ts, 16, L"%02d:%02d:%02d   ", t.wHour, t.wMinute, t.wSecond);
        if (GetWindowTextLengthW(h_log) > 20000) SetWindowTextW(h_log, L"");
        int n = GetWindowTextLengthW(h_log);
        SendMessageW(h_log, EM_SETSEL, n, n);
        SendMessageW(h_log, EM_REPLACESEL, FALSE, (LPARAM)((n ? L"\r\n" : L"") + (ts + wide(s))).c_str());
    }
}
static void sync_sel() {  // mức đang chọn; giá trị lẻ (chỉnh từ iPhone) thì không mức nào sáng, ghi số vào tên hàng
    set_sel(0, pick(RES_W, 4, g_width, -1), g_width, L" px"), set_sel(1, pick(FPS_V, 4, g_fps, -1), g_fps);
    set_sel(2, pick(RATE_V, 5, g_mbps, -1), g_mbps), set_sel(3, g_hevc), set_sel(4, g_remote), set_sel(5, g_disp);
}
static void apply_setting(int grp, int v) {  // v: giá trị (độ phân giải, fps, Mbps) hoặc 0/1
    if (grp == 0) g_width = v;
    if (grp == 1) g_fps = v;
    if (grp == 2) g_mbps = v;
    if (grp == 3) g_hevc = v == 1;
    if (grp == 4) g_remote = v == 1;  // luồng nền tự mở/đóng cổng router
    if (grp == 5) g_disp = v;
    sync_sel();
    save_settings();
    if (grp == 4) return;
    std::lock_guard g(g_cmu);
    if (g_current && grp == 5) g_current->disp = -1;  // chọn trên PC thì thắng lựa chọn của TV
    if (g_current) g_current->restart = true;  // phát lại ngay với cài đặt mới, iPhone không phải nối lại
}

// ---- Hộp tạo/đổi tài khoản ----
constexpr int DLG_W = 360, DLG_H = 404;
static string edit_text(HWND e) {
    int n = GetWindowTextLengthW(e);
    std::wstring w(n + 1, 0);
    GetWindowTextW(e, w.data(), n + 1);
    w.resize(n);
    string s = n ? utf8(w) : "";
    SecureZeroMemory(w.data(), w.size() * sizeof(wchar_t));
    return s;
}
static void account_save(HWND dlg) {
    bool change = has_account();
    string u = edit_text(g_dlg_edits[0]), p1 = edit_text(g_dlg_edits[1]), p2 = edit_text(g_dlg_edits[2]);
    HCURSOR oc = SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_WAIT));  // băm 600 000 vòng mất chừng nửa giây
    string err = p1 != p2 ? "Hai lần nhập mật khẩu không khớp." : set_account(u, p1);
    SetCursor(oc);
    SecureZeroMemory(p1.data(), p1.size());
    SecureZeroMemory(p2.data(), p2.size());
    if (!err.empty()) {
        SetWindowTextW(h_dlgerr, wide(err).c_str());
        return;
    }
    if (change) {  // đổi tài khoản: mọi thiết bị phải đăng nhập lại bằng mật khẩu mới
        forget_devices();
        std::lock_guard g(g_cmu);
        if (g_current) g_current->kick(4001, "Tài khoản đã đổi");
    }
    logf(change ? "Đã đổi tài khoản \"%s\": mọi thiết bị phải đăng nhập lại" : "Đã tạo tài khoản \"%s\"", trim(u).c_str());
    DestroyWindow(dlg);
}
static LRESULT CALLBACK dlg_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:  // ô nhập: nền sáng hơn, ô đang gõ viền xanh
        buffered_paint(h, [h](HDC m, RECT) {
            Gdiplus::Graphics g(m);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            HWND f = GetFocus();
            for (HWND e : g_dlg_edits) {
                RECT r;
                GetWindowRect(e, &r);
                MapWindowPoints(nullptr, h, (POINT*)&r, 2);
                float x = r.left - S(16) + 0.5f, y = r.top - S(8) + 0.5f, w = r.right - r.left + S(32), hh = r.bottom - r.top + S(16);
                rrect(g, x, y, w, hh, (float)S(7), P[R_BTN], P[f == e ? R_BLUE : R_HAIR], f == e ? 2.f : 1.f);
            }
        });
        return 0;
    case WM_DRAWITEM: draw_item((DRAWITEMSTRUCT*)lp); return TRUE;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
        if (LRESULT r = ctl_color(wp, lp)) return r;
        break;
    case WM_COMMAND:
        if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) InvalidateRect(h, nullptr, FALSE);
        else if (LOWORD(wp) == ID_ACC_SAVE || LOWORD(wp) == IDOK) g_dlg_save(h);  // IDOK: phím Enter
        else if (LOWORD(wp) == ID_ACC_CANCEL || LOWORD(wp) == IDCANCEL) DestroyWindow(h);  // IDCANCEL: phím Esc
        return 0;
    case WM_DESTROY:
        std::erase_if(g_ctls, [h](const Ctl& c) { return c.parent == h; });
        g_dlg_edits.clear();
        g_dlg = nullptr;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
// Hộp riêng (tài khoản, mã QR) đặt giữa cửa sổ chính; run_modal khoá cửa sổ chính tới khi hộp đóng (như hộp thoại hệ thống).
static void open_dialog(const wchar_t* cls, WNDPROC proc, const wchar_t* title, int w, int h) {
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(hi, cls, &wc)) {
        wc = {sizeof wc};
        wc.lpfnWndProc = proc, wc.hInstance = hi, wc.lpszClassName = cls;
        wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1)), wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
        RegisterClassExW(&wc);
    }
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    g_dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_COMPOSITED, cls, title, style, 0, 0, 100, 100, g_hwnd, nullptr, hi, nullptr);
    RECT rc{0, 0, S(w), S(h)}, o;
    AdjustWindowRectExForDpi(&rc, style, FALSE, WS_EX_DLGMODALFRAME, GetDpiForWindow(g_hwnd));
    GetWindowRect(g_hwnd, &o);
    int ww = rc.right - rc.left, hh = rc.bottom - rc.top;
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT a = mi.rcWork;  // giữa cửa sổ chính, không lòi khỏi màn hình
    if (g_test) a = {o.left, o.top, o.left + 4000, o.top + 4000};  // chạy thử: nằm ngoài màn hình cùng cửa sổ chính
    int x = std::clamp((int)(o.left + (o.right - o.left - ww) / 2), (int)a.left, std::max((int)a.left, (int)a.right - ww));
    int y = std::clamp((int)(o.top + (o.bottom - o.top - hh) / 2), (int)a.top, std::max((int)a.top, (int)a.bottom - hh));
    SetWindowPos(g_dlg, nullptr, x, y, ww, hh, SWP_NOZORDER | SWP_NOACTIVATE);
}
static void run_modal(HWND focus) {
    layout();
    apply_theme();
    ShowWindow(g_dlg, g_test ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!g_test) SetFocus(focus);  // SetFocus kéo cả cửa sổ lên trước
    EnableWindow(g_hwnd, FALSE);
    MSG m{};
    while (g_dlg && GetMessageW(&m, nullptr, 0, 0) > 0)
        if (!IsDialogMessageW(g_dlg, &m)) TranslateMessage(&m), DispatchMessageW(&m);
    if (m.message == WM_QUIT) PostQuitMessage((int)m.wParam);
    EnableWindow(g_hwnd, TRUE);
    if (!g_test) SetForegroundWindow(g_hwnd);
    refresh_status();
}
static void account_dialog() {
    if (g_dlg) return;
    bool change = has_account();
    open_dialog(L"RemoteDeskAccount", dlg_proc, change ? L"Đổi tài khoản" : L"Tạo tài khoản", DLG_W, DLG_H);
    g_dlg_save = account_save;

    label(change ? L"Đổi tài khoản" : L"Tạo tài khoản", 28, 22, 304, 44, F_HEAD, R_INK, R_CANVAS, SS_LEFT, g_dlg);
    label(change ? L"Mọi thiết bị đang đăng nhập sẽ phải đăng nhập lại bằng mật khẩu mới."
                 : L"iPhone, TV, trình duyệt đăng nhập bằng tài khoản này để điều khiển PC, ở nhà hay ở ngoài.",
          28, 70, 304, 38, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    const wchar_t* names[] = {L"Tên đăng nhập", L"Mật khẩu (ít nhất 8 ký tự)", L"Nhập lại mật khẩu"};
    for (int i = 0; i < 3; i++) {
        int y = 118 + i * 70;
        label(names[i], 28, y, 304, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
        g_dlg_edits.push_back(ctl(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | (i ? ES_PASSWORD : 0), 44, y + 30, 272, 22,
                                  ID_ACC_EDIT + i, F_BODY, R_INK, R_BTN, g_dlg));
        SendMessageW(g_dlg_edits.back(), EM_LIMITTEXT, i ? 256 : 64, 0);
    }
    SetWindowTextW(g_dlg_edits[0], wide(account_user()).c_str());
    h_dlgerr = label(L"", 28, 322, 304, 20, F_SMALL, R_ORANGE, R_CANVAS, SS_LEFT, g_dlg);
    ctl(L"BUTTON", L"Huỷ", WS_TABSTOP | BS_OWNERDRAW, 152, 354, 84, 34, ID_ACC_CANCEL, F_SMALL, R_INK, R_CANVAS, g_dlg);
    ctl(L"BUTTON", change ? L"Lưu" : L"Tạo", WS_TABSTOP | BS_OWNERDRAW, 246, 354, 86, 34, ID_ACC_SAVE, F_SMALL, R_BLUE, R_CANVAS, g_dlg);
    run_modal(g_dlg_edits[change ? 1 : 0]);
}

// ---- Hộp tên miền riêng ----
constexpr int DDNS_H = 380;
static void ddns_save(HWND dlg) {
    string raw = trim(edit_text(g_dlg_edits[0])), host = ddns_norm(raw), tok = trim(edit_text(g_dlg_edits[1]));
    const wchar_t* err = !raw.empty() && host.empty() ? L"Tên miền chỉ gồm chữ không dấu, số, dấu chấm và gạch ngang."
                         : !tok.empty() && !host.ends_with(".duckdns.org") ? L"Token chỉ dùng cho tên miền .duckdns.org."
                         : nullptr;
    if (err) return (void)SetWindowTextW(h_dlgerr, err);
    {
        std::lock_guard g(g_ddnsmu);
        g_ddns = host, g_ddns_token = tok, g_ddns_ip.clear();
    }
    save_settings();
    g_net_kick = true;
    if (host.empty()) logf("Đã bỏ tên miền riêng");
    else logf("Tên miền riêng: %s%s", host.c_str(), g_remote ? "" : ". Bật \"Từ Internet\" để iPhone ở xa dùng được");
    DestroyWindow(dlg);
}
static void ddns_dialog() {
    if (g_dlg) return;
    open_dialog(L"RemoteDeskAccount", dlg_proc, L"Tên miền riêng", DLG_W, DDNS_H);
    g_dlg_save = ddns_save;
    label(L"Tên miền riêng", 28, 22, 304, 44, F_HEAD, R_INK, R_CANVAS, SS_LEFT, g_dlg);
    label(L"Thiết bị ở xa vào bằng tên này cùng tài khoản, kể cả khi nhà đổi IP. Tạo miễn phí ở duckdns.org rồi chép token vào "
          L"đây. Modem đã tự cập nhật DDNS thì chỉ cần điền tên.",
          28, 70, 304, 72, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    const wchar_t* names[] = {L"Tên miền, ví dụ nhacuatoi.duckdns.org", L"Token DuckDNS (bỏ trống nếu modem tự cập nhật)"};
    for (int i = 0; i < 2; i++) {
        int y = 150 + i * 70;
        label(names[i], 28, y, 304, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
        g_dlg_edits.push_back(ctl(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | (i ? ES_PASSWORD : 0), 44, y + 30, 272, 22,
                                  ID_ACC_EDIT + i, F_BODY, R_INK, R_BTN, g_dlg));
        SendMessageW(g_dlg_edits.back(), EM_LIMITTEXT, 253, 0);
    }
    {
        std::lock_guard g(g_ddnsmu);
        SetWindowTextW(g_dlg_edits[0], wide(g_ddns).c_str());
        SetWindowTextW(g_dlg_edits[1], wide(g_ddns_token).c_str());
    }
    h_dlgerr = label(L"", 28, 290, 304, 20, F_SMALL, R_ORANGE, R_CANVAS, SS_LEFT, g_dlg);
    ctl(L"BUTTON", L"Huỷ", WS_TABSTOP | BS_OWNERDRAW, 152, 326, 84, 34, ID_ACC_CANCEL, F_SMALL, R_INK, R_CANVAS, g_dlg);
    ctl(L"BUTTON", L"Lưu", WS_TABSTOP | BS_OWNERDRAW, 246, 326, 86, 34, ID_ACC_SAVE, F_SMALL, R_BLUE, R_CANVAS, g_dlg);
    run_modal(g_dlg_edits[0]);
}

// ---- Cửa sổ điều khiển iPhone (TrollVNC) ----
#define WM_APP_VNCSIZE (WM_APP + 3)  // khung iPhone đổi cỡ (lúc vào, lúc xoay máy): chỉnh cửa sổ theo dáng mới
struct Vnc {
    std::mutex m;  // fb, w, h, status, title
    std::vector<uint32_t> fb;
    int w = 0, h = 0;
    std::wstring status = L"Đang kết nối tới iPhone…", title;
    std::mutex wm;  // ghi socket từ luồng giao diện (chạm, phím) và luồng mạng
    SOCKET s = INVALID_SOCKET;
    std::atomic<bool> stop{false};
    std::atomic<HWND> hwnd{nullptr};
    int buttons = 0, px = 0, py = 0;  // của luồng giao diện
    std::vector<uint32_t> keys;       // phím đang giữ: thả hết khi cửa sổ mất focus, tránh kẹt phím trên iPhone
    bool send(const void* p, size_t n) {
        std::lock_guard g(wm);
        return s != INVALID_SOCKET && send_all(s, (const char*)p, n);
    }
    void pointer(int mask, int x, int y) {
        uint8_t b[6] = {5, (uint8_t)mask, (uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(y >> 8), (uint8_t)y};
        send(b, 6);
    }
    void key(uint32_t k, bool down) {
        uint8_t b[8] = {4, (uint8_t)down, 0, 0, (uint8_t)(k >> 24), (uint8_t)(k >> 16), (uint8_t)(k >> 8), (uint8_t)k};
        send(b, 8);
    }
    void say(const wchar_t* msg) {
        {
            std::lock_guard g(m);
            status = msg, w = h = 0, fb.clear();
        }
        if (HWND x = hwnd) InvalidateRect(x, nullptr, FALSE);
    }
};

// Một phiên RFB 3.8 tới đầu bên kia đã nối; trả lời lỗi để hiện trong cửa sổ (nullptr = người dùng đóng cửa sổ).
static const wchar_t* vnc_session(Vnc& v, SOCKET s, const string& pass) {
    ReadFn rd = [s](void* p, size_t n) {
        for (size_t got = 0; got < n;) {
            int r = recv(s, (char*)p + got, (int)std::min<size_t>(n - got, 1 << 20), 0);
            if (r <= 0) return false;
            got += r;
        }
        return true;
    };
    auto skip = [&](size_t n) {
        char tmp[4096];
        for (size_t k; n; n -= k)
            if (!rd(tmp, k = std::min(n, sizeof tmp))) return false;
        return true;
    };
    auto u16 = [](const uint8_t* p) { return p[0] << 8 | p[1]; };
    auto u32 = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    const wchar_t *lost = L"Mất kết nối với iPhone.", *bad = L"iPhone gửi dữ liệu hình không hợp lệ.";
    char ver[12];
    if (!rd(ver, 12) || memcmp(ver, "RFB 003.", 8)) return L"Địa chỉ này không phải TrollVNC (VNC).";
    if (atoi(ver + 8) < 8) return L"Máy chủ VNC quá cũ (cần RFB 3.8).";
    uint8_t n, b[24];
    if (!v.send("RFB 003.008\n", 12) || !rd(&n, 1)) return lost;
    if (!n) return L"iPhone từ chối kết nối.";
    std::vector<uint8_t> types(n);
    if (!rd(types.data(), n)) return lost;
    auto has = [&](uint8_t t) { return std::find(types.begin(), types.end(), t) != types.end(); };
    uint8_t sec = has(1) ? 1 : has(2) ? 2 : 0;  // 1 = không mật khẩu, 2 = mật khẩu VNC
    if (!sec) return L"iPhone dùng kiểu đăng nhập VNC chưa hỗ trợ.";
    if (sec == 2 && pass.empty()) return L"TrollVNC có đặt mật khẩu: bấm \"Điều khiển\" trên cửa sổ Remote Desk và nhập mật khẩu VNC.";
    if (!v.send(&sec, 1)) return lost;
    if (sec == 2) {
        uint8_t ch[16], r[16];
        if (!rd(ch, 16) || !vnc_auth(pass, ch, r) || !v.send(r, 16)) return lost;
    }
    if (!rd(b, 4)) return lost;
    if (u32(b)) return sec == 2 ? L"Sai mật khẩu VNC." : L"iPhone từ chối kết nối.";
    uint8_t shared = 1;
    if (!v.send(&shared, 1) || !rd(b, 24)) return lost;
    int W = u16(b), H = u16(b + 2);
    uint32_t nl = u32(b + 20);
    if (!W || !H || W > 8192 || H > 8192 || nl > 4096) return bad;
    string name(nl, '\0');
    if (!rd(name.data(), nl)) return lost;
    // 32 bit, little-endian, đỏ ở bit 16: trong bộ nhớ là B, G, R, X, đúng thứ tự DIB của Windows
    const uint8_t pf[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
    // Tight, CopyRect, Raw, đổi cỡ khung (xoay máy), JPEG chất lượng 6, nén zlib mức 2 (như mặc định của noVNC)
    const int32_t enc[] = {7, 1, 0, -223, -26, -254};
    std::vector<uint8_t> se = {2, 0, 0, (uint8_t)std::size(enc)};
    for (int32_t e : enc)
        for (int i = 3; i >= 0; i--) se.push_back((uint8_t)(e >> (8 * i)));
    if (!v.send(pf, 20) || !v.send(se.data(), se.size())) return lost;
    auto resize = [&](int w, int h) {
        {
            std::lock_guard g(v.m);
            v.w = w, v.h = h, v.fb.assign((size_t)w * h, 0);
            v.title = L"iPhone " + wide(name) + L" (TrollVNC)  ·  chuột phải: Home  ·  chuột giữa: nút nguồn  ·  Ctrl = ⌘";
        }
        if (HWND x = v.hwnd) PostMessageW(x, WM_APP_VNCSIZE, 0, 0);
    };
    resize(W, H);
    logf("Đang điều khiển iPhone \"%s\" (%dx%d) qua TrollVNC", name.c_str(), W, H);
    Tight tight;
    std::vector<uint32_t> px;
    for (bool full = true; !v.stop;) {  // full: xin cả màn (lúc đầu và sau khi khung đổi cỡ), không thì chỉ phần đổi
        {
            std::lock_guard g(v.m);
            W = v.w, H = v.h;
        }
        uint8_t q[10] = {3, (uint8_t)!full, 0, 0, 0, 0, (uint8_t)(W >> 8), (uint8_t)W, (uint8_t)(H >> 8), (uint8_t)H};
        full = false;
        if (!v.send(q, 10)) return v.stop ? nullptr : lost;
        uint8_t t;
        for (;;) {  // bỏ qua chuông, clipboard, bảng màu tới khi gặp khung hình
            if (!rd(&t, 1)) return v.stop ? nullptr : lost;
            if (t == 0) break;
            if (t == 2) continue;
            if (t == 1 ? !(rd(b, 5) && skip(u16(b + 3) * 6)) : t == 3 ? !(rd(b, 7) && skip(u32(b + 3))) : true)
                return v.stop ? nullptr : lost;
        }
        if (!rd(b, 3)) return v.stop ? nullptr : lost;
        for (int i = 0, nr = u16(b + 1); i < nr; i++) {
            if (!rd(b, 12)) return v.stop ? nullptr : lost;
            int x = u16(b), y = u16(b + 2), w = u16(b + 4), h = u16(b + 6);
            int32_t e = (int32_t)u32(b + 8);
            if (e == -223) {  // TrollVNC xoay khung theo máy: xin lại toàn màn với cỡ mới
                if (!w || !h || w > 8192 || h > 8192) return bad;
                resize(w, h);
                W = w, H = h, full = true;
                continue;
            }
            if (x + w > W || y + h > H) return bad;
            if (e == 1) {
                if (!rd(b, 4)) return lost;
                int sx = u16(b), sy = u16(b + 2);
                if (sx + w > W || sy + h > H) return bad;
                std::lock_guard g(v.m);
                px.resize((size_t)w * h);
                for (int r = 0; r < h; r++) memcpy(&px[(size_t)r * w], &v.fb[(size_t)(sy + r) * W + sx], w * 4);
                for (int r = 0; r < h; r++) memcpy(&v.fb[(size_t)(y + r) * W + x], &px[(size_t)r * w], w * 4);
                continue;
            }
            if (e == 0) {
                px.resize((size_t)w * h);
                if (!rd(px.data(), px.size() * 4)) return lost;
            } else if (e == 7) {
                if (!tight.rect(rd, w, h, px)) return bad;
            } else {
                return L"iPhone gửi kiểu mã hoá hình chưa hỗ trợ.";
            }
            std::lock_guard g(v.m);
            for (int r = 0; r < h; r++) memcpy(&v.fb[(size_t)(y + r) * W + x], &px[(size_t)r * w], w * 4);
        }
        if (HWND x = v.hwnd) InvalidateRect(x, nullptr, FALSE);
    }
    return nullptr;
}
static void vnc_thread(std::shared_ptr<Vnc> v, string host, int port, string pass) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // WIC giải JPEG
    const wchar_t* err = L"Không kết nối được iPhone. Kiểm tra TrollVNC đã bật và iPhone cùng mạng Wi‑Fi với PC.";
    if (SOCKET s = tcp_connect(host, port, 5000); s != INVALID_SOCKET) {
        {
            std::lock_guard g(v->wm);
            v->s = s;
        }
        if (v->stop) shutdown(s, SD_BOTH);  // cửa sổ đã đóng trong lúc đang nối
        err = vnc_session(*v, s, pass);
        {
            std::lock_guard g(v->wm);
            v->s = INVALID_SOCKET;
        }
        closesocket(s);
    }
    if (err && !v->stop) {
        v->say(err);
        logf("iPhone (TrollVNC): %s", utf8(err).c_str());
    }
    CoUninitialize();
}

static RECT vnc_fit(const RECT& cr, int w, int h) {  // giữ đúng tỉ lệ hình iPhone, viền đen hai bên
    int dw = cr.right, dh = (int)((int64_t)cr.right * h / w);
    if (dh > cr.bottom) dh = cr.bottom, dw = (int)((int64_t)cr.bottom * w / h);
    int x = (cr.right - dw) / 2, y = (cr.bottom - dh) / 2;
    return {x, y, x + dw, y + dh};
}
static void center_note(HDC m, RECT r, const std::wstring& s) {  // dòng báo giữa nền đen: đang nối, lỗi
    InflateRect(&r, -S(28), 0);
    HGDIOBJ of = SelectObject(m, g_font[F_BODY]);
    SetTextColor(m, RGB(235, 235, 240));
    SetBkMode(m, TRANSPARENT);
    RECT c = r;
    DrawTextW(m, s.c_str(), -1, &c, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
    r.top += (r.bottom - r.top - (c.bottom - c.top)) / 2;
    DrawTextW(m, s.c_str(), -1, &r, DT_CENTER | DT_WORDBREAK);
    SelectObject(m, of);
}
static std::shared_ptr<Vnc> g_vnc;  // một lúc một iPhone
static LRESULT CALLBACK vnc_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* v = (Vnc*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!v) return DefWindowProcW(h, msg, wp, lp);
    auto at = [&](int cx, int cy) {  // toạ độ trong cửa sổ -> điểm ảnh trên iPhone
        RECT cr;
        GetClientRect(h, &cr);
        std::lock_guard g(v->m);
        if (!v->w) return false;
        RECT d = vnc_fit(cr, v->w, v->h);
        v->px = std::clamp((int)((int64_t)(cx - d.left) * v->w / std::max<LONG>(1, d.right - d.left)), 0, v->w - 1);
        v->py = std::clamp((int)((int64_t)(cy - d.top) * v->h / std::max<LONG>(1, d.bottom - d.top)), 0, v->h - 1);
        return true;
    };
    auto press = [&](int bit, bool down) {
        if (!at((short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        v->buttons = down ? v->buttons | bit : v->buttons & ~bit;
        v->pointer(v->buttons, v->px, v->py);
        if (down) SetCapture(h);
        else if (!v->buttons) ReleaseCapture();
        return 0;
    };
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:
        buffered_paint(h, [v](HDC m, RECT cr) {
            FillRect(m, &cr, (HBRUSH)GetStockObject(BLACK_BRUSH));
            std::lock_guard g(v->m);
            if (v->w) {
                RECT d = vnc_fit(cr, v->w, v->h);
                BITMAPINFO bi{};
                bi.bmiHeader = {sizeof(BITMAPINFOHEADER), v->w, -v->h, 1, 32, BI_RGB};
                SetStretchBltMode(m, HALFTONE);
                SetBrushOrgEx(m, 0, 0, nullptr);
                StretchDIBits(m, d.left, d.top, d.right - d.left, d.bottom - d.top, 0, 0, v->w, v->h, v->fb.data(), &bi,
                              DIB_RGB_COLORS, SRCCOPY);
                return;
            }
            center_note(m, cr, v->status);
        });
        return 0;
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_APP_VNCSIZE: {
        int w, hh;
        std::wstring title;
        {
            std::lock_guard g(v->m);
            w = v->w, hh = v->h, title = v->title;
        }
        if (!w) return 0;
        SetWindowTextW(h, title.c_str());
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        RECT wa = mi.rcWork, cur;
        double sc = std::min({(wa.right - wa.left) * 0.9 / w, (wa.bottom - wa.top) * 0.9 / hh, 1.0});
        RECT rc{0, 0, (LONG)(w * sc), (LONG)(hh * sc)};
        AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(h));
        int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
        GetWindowRect(h, &cur);  // giữ tâm cửa sổ, không tràn khỏi màn hình
        int x = std::max<int>(wa.left, std::min<int>((cur.left + cur.right - ww) / 2, wa.right - ww));
        int y = std::max<int>(wa.top, std::min<int>((cur.top + cur.bottom - wh) / 2, wa.bottom - wh));
        SetWindowPos(h, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_LBUTTONDOWN: return press(1, true);  // chạm
    case WM_LBUTTONUP: return press(1, false);
    case WM_MBUTTONDOWN: return press(2, true);  // nút nguồn (giữ lâu như bấm giữ thật)
    case WM_MBUTTONUP: return press(2, false);
    case WM_RBUTTONDOWN: return press(4, true);  // nút Home
    case WM_RBUTTONUP: return press(4, false);
    case WM_MOUSEMOVE:
        if (v->buttons && at((short)LOWORD(lp), (short)HIWORD(lp))) v->pointer(v->buttons, v->px, v->py);
        return 0;
    case WM_MOUSEWHEEL: {  // TrollVNC đổi một nấc bánh xe thành một lần vuốt ngắn
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        ScreenToClient(h, &p);
        if (!at(p.x, p.y)) return 0;
        int bit = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 8 : 16;
        v->pointer(v->buttons | bit, v->px, v->py);
        v->pointer(v->buttons, v->px, v->py);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        if (wp == VK_F4 && GetKeyState(VK_MENU) < 0) break;  // Alt+F4 vẫn đóng cửa sổ
        if (down && (lp & (1 << 30))) return 0;              // bỏ lặp phím của Windows: iPhone tự lặp khi giữ
        if (uint32_t k = vnc_keysym((UINT)wp)) {
            v->key(k, down);
            if (down) v->keys.push_back(k);
            else std::erase(v->keys, k);
        }
        return 0;
    }
    case WM_SYSCHAR: return 0;  // không kêu "bíp" khi giữ Alt (Option)
    case WM_KILLFOCUS:
        for (uint32_t k : v->keys) v->key(k, false);
        v->keys.clear();
        if (v->buttons) v->buttons = 0, v->pointer(0, v->px, v->py);
        return 0;
    case WM_DESTROY: {
        v->stop = true;
        {
            std::lock_guard g(v->wm);
            if (v->s != INVALID_SOCKET) shutdown(v->s, SD_BOTH);  // luồng mạng đang chờ đọc: cho nó thoát
        }
        v->hwnd = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        if (g_vnc.get() == v) g_vnc.reset();
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void vnc_open(const string& addr, const string& pass) {
    if (g_vnc)
        if (HWND old = g_vnc->hwnd) DestroyWindow(old);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(hi, L"RemoteDeskVnc", &wc)) {
        wc = {sizeof wc};
        wc.lpfnWndProc = vnc_proc, wc.hInstance = hi, wc.lpszClassName = L"RemoteDeskVnc";
        wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1)), wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
        RegisterClassExW(&wc);
    }
    // Mở trên màn đang có cửa sổ chính (khi chơi game người dùng để cửa sổ chính ở màn phụ), cỡ tạm theo dáng iPhone
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT wa = mi.rcWork;
    int h = (wa.bottom - wa.top) * 8 / 10, w = h * 9 / 19;
    HWND hw = CreateWindowExW(0, L"RemoteDeskVnc", L"iPhone (TrollVNC)", WS_OVERLAPPEDWINDOW, wa.left + (wa.right - wa.left - w) / 2,
                              wa.top + (wa.bottom - wa.top - h) / 2, w, h, nullptr, nullptr, hi, nullptr);
    if (!hw) return;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hw, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    auto v = std::make_shared<Vnc>();
    v->hwnd = hw;
    SetWindowLongPtrW(hw, GWLP_USERDATA, (LONG_PTR)v.get());
    g_vnc = v;
    size_t c = addr.rfind(':');
    ShowWindow(hw, SW_SHOW);
    go(vnc_thread, v, addr.substr(0, c), c == string::npos ? 5901 : atoi(addr.c_str() + c + 1), pass);
}

// ---- Hộp địa chỉ iPhone (TrollVNC) ----
static bool g_vnc_go;
static void vnc_save(HWND dlg) {
    string a = trim(edit_text(g_dlg_edits[0])), p = edit_text(g_dlg_edits[1]);
    size_t c = a.rfind(':');
    int port = c == string::npos ? 5901 : atoi(a.c_str() + c + 1);
    if (a.empty() || c == 0 || port <= 0 || port > 65535)
        return (void)SetWindowTextW(h_dlgerr, L"Nhập địa chỉ iPhone, ví dụ 192.168.0.101 hoặc 192.168.0.101:5901.");
    g_vnc_addr = a, g_vnc_pass = p;
    save_settings();
    g_vnc_go = true;
    DestroyWindow(dlg);
}
static void vnc_dialog() {
    if (g_dlg) return;
    g_vnc_go = false;
    string found, name;
    {
        std::lock_guard g(g_rfbmu);
        found = g_rfb_addr, name = g_rfb_name;
    }
    open_dialog(L"RemoteDeskAccount", dlg_proc, L"Điều khiển iPhone", DLG_W, DDNS_H);
    g_dlg_save = vnc_save;
    label(L"Điều khiển iPhone", 28, 22, 304, 44, F_HEAD, R_INK, R_CANVAS, SS_LEFT, g_dlg);
    std::wstring hint = found.empty() ? L"iPhone đã jailbreak và bật TrollVNC, cùng mạng Wi‑Fi với PC. Chưa thấy iPhone nào qua Bonjour: "
                                        L"xem IP ở Cài đặt > TrollVNC trên iPhone rồi nhập vào đây."
                                      : L"Đã tìm thấy " + wide(name) + L" trong mạng nhà. Chuột trái là chạm, chuột phải là nút Home, "
                                        L"chuột giữa là nút nguồn.";
    label(hint.c_str(), 28, 70, 304, 72, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    const wchar_t* names[] = {L"Địa chỉ iPhone (cổng mặc định 5901)", L"Mật khẩu VNC (bỏ trống nếu TrollVNC không đặt)"};
    for (int i = 0; i < 2; i++) {
        int y = 150 + i * 70;
        label(names[i], 28, y, 304, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
        g_dlg_edits.push_back(ctl(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | (i ? ES_PASSWORD : 0), 44, y + 30, 272, 22,
                                  ID_ACC_EDIT + i, F_BODY, R_INK, R_BTN, g_dlg));
        SendMessageW(g_dlg_edits.back(), EM_LIMITTEXT, i ? 8 : 253, 0);  // VNC chỉ dùng 8 ký tự đầu của mật khẩu
    }
    // IP iPhone hay đổi nên ưu tiên chỗ vừa thấy, nhưng máy VNC khác (Mac, PC) không được đè địa chỉ iPhone đã lưu
    bool troll = name.find("TrollVNC") != string::npos;
    SetWindowTextW(g_dlg_edits[0], wide(!found.empty() && (troll || g_vnc_addr.empty()) ? found : g_vnc_addr).c_str());
    SetWindowTextW(g_dlg_edits[1], wide(g_vnc_pass).c_str());
    h_dlgerr = label(L"", 28, 290, 304, 20, F_SMALL, R_ORANGE, R_CANVAS, SS_LEFT, g_dlg);
    ctl(L"BUTTON", L"Huỷ", WS_TABSTOP | BS_OWNERDRAW, 152, 326, 84, 34, ID_ACC_CANCEL, F_SMALL, R_INK, R_CANVAS, g_dlg);
    ctl(L"BUTTON", L"Kết nối", WS_TABSTOP | BS_OWNERDRAW, 246, 326, 86, 34, ID_ACC_SAVE, F_SMALL, R_BLUE, R_CANVAS, g_dlg);
    run_modal(g_dlg_edits[0]);
    if (g_vnc_go) vnc_open(g_vnc_addr, g_vnc_pass);  // mở sau khi hộp đóng hẳn, để cửa sổ iPhone nằm trên cùng
}

// ======================= Điều khiển PC khác =======================
// Cửa sổ kiểu Moonlight ngay trong app, nói cùng giao thức với app iPhone và TV: TLS (ghim chứng chỉ) + WebSocket, hình giải mã
// và xoay bằng GPU (Player). Chuột thường: con trỏ tới đâu PC kia theo tới đó; Chuột game: gửi độ dời như chuột cắm thẳng.
// Hình đi UDP khi mạng cho qua (UdpVideo), không thì TCP. shortcut: tiếng luôn đi TCP; mạng rớt gói nhiều thì tiếng khựng trước hình.
struct Pc {  // PC đã đăng nhập một lần: lần sau vào thẳng bằng khoá thiết bị
    string name, addrs, user, cert, token;  // addrs: "ip:cổng,ip:cổng"; cert: SHA-256 chứng chỉ đã ghim
    int rot = 0;
};
constexpr int PC_MAX = 10;
static std::vector<Pc> g_pcs;  // dùng gần nhất trước (g_pcmu)

static std::vector<string> split(const string& s, char c) {
    std::vector<string> v;
    std::stringstream ss(s);
    for (string x; std::getline(ss, x, c);) if (!x.empty()) v.push_back(x);
    return v;
}
static std::vector<string> jlist(const string& m, const char* key) {  // mảng chuỗi JSON (địa chỉ PC kia báo)
    std::vector<string> v;
    size_t p = jfind(m, key), e = p == string::npos ? p : m.find(']', p);
    if (e == string::npos || m[p] != '[') return v;
    for (size_t a; (a = m.find('"', p)) < e; p = a + 1) {
        size_t b = m.find('"', a + 1);
        if (b >= e) break;
        v.push_back(m.substr(a + 1, b - a - 1)), a = b;
    }
    return v;
}
static string addr_norm(string a) {  // "192.168.1.5" -> "192.168.1.5:8443"; bỏ https:// người dùng chép từ trình duyệt
    a = trim(a);
    if (size_t p = a.find("://"); p != string::npos) a = a.substr(p + 3);
    a = a.substr(0, a.find('/'));
    size_t c = a.rfind(':');
    int port = c == string::npos ? 8443 : atoi(a.c_str() + c + 1);
    string host = a.substr(0, c);
    bool ok = !host.empty() && host.size() < 254 && std::all_of(host.begin(), host.end(), [](unsigned char x) { return x < 128 && (isalnum(x) || x == '.' || x == '-'); });
    return ok && port > 0 && port < 65536 ? host + ":" + std::to_string(port) : "";
}
static bool is_self(const string& addr) {  // nối vào chính mình thì chuột phím chạy vòng tròn
    auto ips = local_ips();
    return std::find(ips.begin(), ips.end(), addr.substr(0, addr.rfind(':'))) != ips.end() && addr.ends_with(":" + std::to_string(g_port));
}
static std::wstring pc_sec(int i) { return L"pc" + std::to_wstring(i); }
static void load_pcs() {
    auto rd = [](const std::wstring& sec, const wchar_t* k) {
        wchar_t b[4096];
        GetPrivateProfileStringW(sec.c_str(), k, L"", b, 4096, ini_path().c_str());
        return utf8(b);
    };
    std::lock_guard g(g_pcmu);
    g_pcs.clear();
    for (int i = 0; i < PC_MAX; i++) {
        auto sec = pc_sec(i);
        Pc p{url_dec(rd(sec, L"name")), rd(sec, L"addrs"), url_dec(rd(sec, L"user")), rd(sec, L"cert"), dpapi(unhex(rd(sec, L"token")), false),
             atoi(rd(sec, L"rot").c_str()) & 3};
        if (!p.addrs.empty()) g_pcs.push_back(p);
    }
}
static void save_pcs() {  // gọi khi đang giữ g_pcmu. Khoá thiết bị mã hoá DPAPI: chỉ tài khoản Windows này đọc được
    if (g_pcs.size() > PC_MAX) g_pcs.resize(PC_MAX);
    for (int i = 0; i < PC_MAX; i++) {
        auto sec = pc_sec(i), ini = ini_path();
        if (i >= (int)g_pcs.size()) {
            WritePrivateProfileStringW(sec.c_str(), nullptr, nullptr, ini.c_str());
            continue;
        }
        auto& p = g_pcs[i];
        string t = dpapi(p.token, true), all;  // "khoá=giá trị" ngăn nhau bằng \0
        for (auto& [k, v] : {std::pair<const char*, string>{"name", url_enc(p.name)}, {"addrs", p.addrs}, {"user", url_enc(p.user)}, {"cert", p.cert},
                             {"token", hexs((const uint8_t*)t.data(), t.size())}, {"rot", std::to_string(p.rot)}})
            all += string(k) + "=" + v + '\0';
        WritePrivateProfileSectionW(sec.c_str(), wide(all).c_str(), ini.c_str());
    }
}
static bool same_pc(const Pc& a, const Pc& b) {  // theo tên máy; chưa biết tên thì theo địa chỉ (hai mạng khác nhau hay trùng 192.168.x.x)
    if (!a.name.empty() && !b.name.empty()) return !_stricmp(a.name.c_str(), b.name.c_str());
    auto x = split(a.addrs, ','), y = split(b.addrs, ',');
    return std::any_of(x.begin(), x.end(), [&](auto& i) { return std::find(y.begin(), y.end(), i) != y.end(); });
}
static void remember_pc(const Pc& p) {  // lên đầu danh sách
    std::lock_guard g(g_pcmu);
    std::erase_if(g_pcs, [&](auto& x) { return same_pc(x, p); });
    g_pcs.insert(g_pcs.begin(), p);
    save_pcs();
}
static std::vector<string> pc_targets(const Pc& p) {  // chỗ vừa thấy trong mạng này trước, rồi các địa chỉ PC đó từng báo
    std::vector<string> v;
    {
        std::lock_guard g(g_pcmu);
        if (auto it = g_lan.find(p.name); it != g_lan.end()) v.push_back(it->second);
    }
    for (auto& a : split(p.addrs, ',')) if (std::find(v.begin(), v.end(), a) == v.end()) v.push_back(a);
    return v;
}
// Nối cùng lúc tới mọi địa chỉ (LAN, Tailscale, tên miền, IP công khai), giữ kết nối thông trước: ở nhà hay ở xa đều vào được.
static SOCKET connect_any(const std::vector<string>& addrs, string& used, int ms) {
    struct Race {
        std::mutex m;
        std::condition_variable c;
        SOCKET s = INVALID_SOCKET;
        string used;
        size_t left;
    };
    auto r = std::make_shared<Race>();
    r->left = addrs.size();
    for (auto& a : addrs) {
        bool ok = go([r, a, ms] {
            size_t c = a.rfind(':');
            SOCKET s = tcp_connect(a.substr(0, c), atoi(a.c_str() + c + 1), ms);
            std::lock_guard g(r->m);
            r->left--;
            if (s != INVALID_SOCKET && r->used.empty()) r->s = s, r->used = a;
            else if (s != INVALID_SOCKET) closesocket(s);  // tới sau
            r->c.notify_all();
        });
        std::lock_guard g(r->m);
        r->left -= !ok;
    }
    std::unique_lock g(r->m);
    r->c.wait(g, [&] { return !r->used.empty() || !r->left; });
    used = r->used;
    return r->s;
}

// Véc-tơ nhìn thấy trên màn (hình đã xoay rot*90 độ theo chiều kim đồng hồ) -> véc-tơ trên màn hình PC kia.
static void unrotate(double& x, double& y, int rot) {
    double a = x, b = y;
    if (rot == 1) x = b, y = -a;
    else if (rot == 2) x = -a, y = -b;
    else if (rot == 3) x = -b, y = a;
}

#define WM_APP_VIEW (WM_APP + 4)  // luồng mạng báo cửa sổ điều khiển PC: wParam là VM_*
enum { VM_OPEN, VM_LIVE, VM_DARK, VM_LOST, VM_END };
enum { VE_RETRY, VE_FAIL, VE_LOGIN, VE_CERT };  // phiên kết thúc: tự nối lại / báo lỗi / hỏi tài khoản / hỏi tin chứng chỉ mới
constexpr int VIEW_BAR = 44, VIEW_MIN = 640;  // thanh công cụ: cao, và rộng tối thiểu để đủ nút
struct View : std::enable_shared_from_this<View> {
    string pass;  // mật khẩu vừa gõ, xoá khi PC kia đã cấp khoá thiết bị
    Player play;
    Speaker speaker;  // của luồng mạng
    HWND hwnd = nullptr, video = nullptr, b_full = nullptr, b_game = nullptr, b_sound = nullptr, info = nullptr;
    std::atomic<bool> stop{false}, live{false}, udp{false};  // udp: hình đang đi đường UDP
    std::atomic<int> rot{0};  // số lần xoay 90 độ
    std::atomic<uint64_t> frames{0}, bytes{0};
    std::mutex sm;  // s: luồng giao diện đóng socket cho luồng mạng thoát
    SOCKET s = INVALID_SOCKET;
    std::mutex im;  // các trường dưới: luồng mạng ghi, luồng giao diện đọc
    Pc pc;
    std::wstring note;        // tình hình gửi, nhận file: hiện thay dòng thông số tới note_until
    ULONGLONG note_until = 0;
    std::wstring status = L"Đang kết nối…";
    string enc;
    int vw = 0, vh = 0, q[4] = {-1, -1, -1, -1}, disp[2] = {0, 1}, ping = 0;
    // Hàng đợi gửi: luồng riêng gửi đi để móc bàn phím và cửa sổ không bao giờ phải chờ mạng. Di chuột dồn lại khi mạng bận.
    struct Out { char k; double x, y; string s; };  // k: 'm' vị trí, 'r' độ dời, 'w' cuộn, 'p' tay cầm (x: nút), 's' tin khác
    std::mutex qm;
    std::condition_variable qc;
    std::deque<Out> out;
    // của luồng giao diện
    bool full = false, bar = true, game = false, seen = false;  // seen: đã có hình
    std::wstring mbps = L"0";
    ULONGLONG bar_until = 0;      // toàn màn hình: giữ thanh công cụ tới lúc này cho kịp đọc
    WINDOWPLACEMENT wp{};
    HHOOK hook = nullptr;
    std::vector<UINT> keys;       // phím đang giữ trên PC kia: thả hết khi cửa sổ mất focus
    std::vector<string> buttons;  // nút chuột đang giữ
    uint64_t pf = 0, pb = 0;

    void push(char k, double x, double y, string m = "") {
        if (!live) return;
        {
            std::lock_guard g(qm);
            if (!out.empty() && out.back().k == k && k == 'm') out.back().x = x, out.back().y = y;
            else if (!out.empty() && out.back().k == k && k == 'p' && out.back().x == x) out.back().s = std::move(m);  // cần, cò: chỉ cần số mới nhất
            else if (!out.empty() && out.back().k == k && (k == 'r' || k == 'w')) out.back().x += x, out.back().y += y;
            else if (out.size() < 2000) out.push_back({k, x, y, std::move(m)});
        }
        qc.notify_one();
    }
    void say(const string& m) { push('s', 0, 0, m); }
    Pc snap() {  // bản chép của pc kèm góc xoay đang dùng
        std::lock_guard g(im);
        pc.rot = rot;
        return pc;
    }
    std::wstring who() {
        Pc p = snap();
        return wide(p.name.empty() ? split(p.addrs + ",", ',')[0] : p.name);
    }
    void key(const string& name, bool down) { say(R"({"t":"k","keys":")" + jesc(name) + R"(","d":)" + (down ? "1}" : "0}")); }
    static string json(const Out& o) {
        if (o.k == 's' || o.k == 'p') return o.s;
        char b[96];
        if (o.k == 'm') snprintf(b, sizeof b, R"({"t":"m","x":%.5f,"y":%.5f})", o.x, o.y);
        else snprintf(b, sizeof b, R"({"t":"%c","dx":%.0f,"dy":%.0f})", o.k, o.x, o.y);
        return b;
    }
};
static std::shared_ptr<View> g_view;  // một lúc một PC
static HWND view_hwnd() { return g_view ? g_view->hwnd : nullptr; }

// Nút trên thanh công cụ: hình kèm chữ; "Tiếng" và "Ngắt" chỉ có hình. Phần sau dấu hai chấm (bật, tắt) là cho trình đọc màn hình.
static std::wstring tool_text(int id, const std::wstring& t) { return id == ID_VSOUND || id == ID_VCLOSE ? L"" : t.substr(0, t.find(L':')); }
static void draw_tool(HDC m, int id, const wchar_t* t, int w, int h, bool hot, bool down) {
    bool full = g_view && g_view->full, on = (id == ID_VQUAL && g_panel) || (id == ID_VGAME && g_view && g_view->game);
    if (on || hot) {
        Gdiplus::Graphics g(m);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        rrect(g, 0, 0, (float)w, (float)h, (float)S(6), mix(P[R_CANVAS], P[R_INK], down ? 20 : on ? 14 : 8));
    }
    const wchar_t* glyph = id == ID_VROT ? L"\xE7AD" : id == ID_VFULL ? (full ? L"\xE73F" : L"\xE740") : id == ID_VGAME ? L"\xE962"
                           : id == ID_VSOUND ? (g_sound ? L"\xE767" : L"\xE74F") : id == ID_VCLOSE ? L"\xE711" : L"\xE9E9";
    std::wstring s = tool_text(id, t);
    RECT a{0, 0, s.empty() ? w : S(36), h}, b{S(33), 0, w, h};
    SetTextColor(m, P[R_INK]);
    SelectObject(m, g_font[F_ICON]);
    DrawTextW(m, glyph, -1, &a, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(m, g_font[F_BODY]);
    DrawTextW(m, s.c_str(), -1, &b, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

static void view_status(View& v, const std::wstring& s) {
    {
        std::lock_guard g(v.im);
        v.status = s;
    }
    InvalidateRect(v.hwnd, nullptr, FALSE);
}

// Nối TLS tới PC đã lưu, chỉ nhận đúng chứng chỉ đã ghim. Cùng địa chỉ 192.168.x.x ở mạng khác có thể là máy lạ: sai chứng chỉ thì
// thử các địa chỉ còn lại. t rỗng: không nối được; strange: có máy trả lời nhưng sai chứng chỉ.
struct Dial {
    SOCKET s = INVALID_SOCKET;
    std::unique_ptr<Tls> t;
    string used, cert;
    bool strange = false;
    Dial() = default;
    Dial(Dial&&) = default;
    ~Dial() {
        if (s != INVALID_SOCKET && t) closesocket(s);
    }
};
static Dial dial(const Pc& pc) {
    Dial d;
    for (auto to = pc_targets(pc); !to.empty(); std::erase(to, d.used)) {
        d.s = connect_any(to, d.used, 6000);
        if (d.s == INVALID_SOCKET) break;
        DWORD ms = 15000;  // PC kia trả pong mỗi giây: im 15 giây là mất kết nối
        setsockopt(d.s, SOL_SOCKET, SO_SNDTIMEO, (char*)&ms, sizeof ms);
        setsockopt(d.s, SOL_SOCKET, SO_RCVTIMEO, (char*)&ms, sizeof ms);
        d.t = std::make_unique<Tls>(d.s, true);
        if (d.t->handshake()) {
            d.cert = d.t->peer_hash();
            if (!d.cert.empty() && (pc.cert.empty() || pc.cert == d.cert)) return d;
            d.strange = true;
        }
        d.t.reset(), closesocket(d.s), d.s = INVALID_SOCKET;
    }
    return d;
}

static void view_note(View& v, const std::wstring& s) {
    std::lock_guard g(v.im);
    v.note = s, v.note_until = GetTickCount64() + 6000;
}
// File giữa hai PC: mỗi file một kết nối riêng như app iPhone, không chặn hình. Đóng cửa sổ giữa chừng thì vẫn gửi, tải cho xong.
static string http_head(Tls& t, const string& rq) {  // gửi yêu cầu (nếu có), đọc phần đầu trả lời; rỗng: đứt kết nối
    if (!rq.empty() && !t.send(rq.data(), rq.size())) return "";
    size_t e;
    while ((e = t.plain.find("\r\n\r\n")) == string::npos) if (t.plain.size() > 16384 || !t.fill()) return "";
    string h = t.plain.substr(0, e + 2);
    t.plain.erase(0, e + 4);
    return h;
}
static void view_upload(std::shared_ptr<View> v, std::vector<std::wstring> paths) {
    const Pc pc = v->snap();
    for (auto& p : paths) {
        std::error_code ec;
        std::filesystem::path path(p);
        std::wstring name = path.filename().wstring();
        if (!std::filesystem::is_regular_file(path, ec)) {
            view_note(*v, L"Chỉ gửi được file, bỏ qua thư mục " + name);
            continue;
        }
        uint64_t size = std::filesystem::file_size(path, ec), sent = 0;
        std::ifstream f(path, std::ios::binary);
        Dial d = f ? dial(pc) : Dial();
        bool ok = false;
        if (d.t) {
            string rq = "POST /upload?name=" + url_enc(utf8(name)) + " HTTP/1.1\r\nHost: " + d.used + "\r\nX-Token: " + pc.token + "\r\nContent-Length: " +
                        std::to_string(size) + "\r\n\r\n";
            ok = d.t->send(rq.data(), rq.size());
            std::vector<char> b(1 << 16);
            while (ok && sent < size && (f.read(b.data(), b.size()) || f.gcount())) {
                ok = d.t->send(b.data(), (size_t)f.gcount()), sent += f.gcount();
                view_note(*v, L"Đang gửi " + name + L": " + std::to_wstring(sent * 100 / size) + L"%");
            }
            ok = ok && sent == size && http_head(*d.t, "").starts_with("HTTP/1.1 200");
        }
        view_note(*v, ok ? L"Đã gửi " + name + L" vào Tải về\\Remote Desk của PC kia" : L"Không gửi được " + name);
        logf(ok ? "Đã gửi \"%s\" (%s) sang PC kia" : "Gửi \"%s\" (%s) sang PC kia không được", utf8(name).c_str(), human(size).c_str());
    }
}
static void view_download(std::shared_ptr<View> v, string id, string name) {
    const Pc pc = v->snap();
    Dial d = dial(pc);
    std::filesystem::path dst;
    string head = d.t ? http_head(*d.t, "GET /file?id=" + url_enc(id) + " HTTP/1.1\r\nHost: " + d.used + "\r\nX-Token: " + pc.token + "\r\n\r\n") : "";
    string cl = header(head, lower(head), "content-length");
    if (head.starts_with("HTTP/1.1 200") && !cl.empty() && cl.size() < 16 && cl.find_first_not_of("0123456789") == string::npos) {
        uint64_t len = std::stoull(cl);
        dst = recv_file(*d.t, len, name, [&](uint64_t got) { view_note(*v, L"Đang nhận " + wide(name) + L": " + std::to_wstring(got * 100 / std::max<uint64_t>(1, len)) + L"%"); });
    }
    std::wstring got = dst.filename().wstring();
    view_note(*v, dst.empty() ? L"Không nhận được " + wide(name) : L"Đã nhận " + got + L", lưu trong Tải về\\Remote Desk");
    if (dst.empty()) logf("Tải \"%s\" từ PC kia không được", name.c_str());
    else logf("Đã nhận \"%s\" từ PC kia, lưu trong Tải về\\Remote Desk", utf8(got).c_str()), last_file(L"Vừa nhận " + got);
}

static void wall_fetch(Pc pc);
// Một phiên tới PC kia; trả VE_*. was_live: lần trước đã có hình, nên không nối được thì cứ thử tiếp thay vì báo lỗi.
static int view_session(View& v, std::wstring& why, bool was_live) {
    const Pc pc = v.snap();
    Dial d = dial(pc);
    SOCKET s = d.s;
    auto& t = d.t;
    const string &used = d.used, &h = d.cert;
    {
        std::lock_guard g(v.sm);
        v.s = s;
    }
    struct Closer {  // mọi đường thoát: luồng giao diện không còn thấy socket sắp đóng
        View& v;
        ~Closer() {
            std::lock_guard g(v.sm);
            v.s = INVALID_SOCKET;
        }
    } closer{v};
    if (v.stop) return VE_RETRY;
    if (!t) {
        if (d.strange) return VE_CERT;
        why = L"Không kết nối được tới " + v.who() +
              L". Kiểm tra PC đó đang bật, Remote Desk đang mở, và hai máy cùng mạng (hoặc PC đó đã bật \"Từ Internet\" hay Tailscale).";
        return was_live ? VE_RETRY : VE_FAIL;
    }
    uint8_t rk[16];
    BCryptGenRandom(nullptr, rk, sizeof rk, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    string rq = "GET /ws HTTP/1.1\r\nHost: " + used + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                b64(rk, sizeof rk) + "\r\n\r\n";
    string head = http_head(*t, rq);
    if (head.empty()) return VE_RETRY;
    if (!head.starts_with("HTTP/1.1 101")) return why = L"Máy ở địa chỉ này không phải Remote Desk.", VE_FAIL;
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(v.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int fw = mi.rcMonitor.right - mi.rcMonitor.left, fh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (pc.rot & 1) std::swap(fw, fh);
    static const bool hevc = Player::find(true);
    string auth = R"({"token":")" + pc.token + "\"" + (v.pass.empty() ? "" : R"(,"user":")" + jesc(pc.user) + R"(","pass":")" + jesc(v.pass) + "\"") +
                  R"(,"hevc":)" + (hevc ? "true" : "false") + R"(,"audio":)" + (g_sound ? "true" : "false") + R"(,"clip":)" + (g_clip ? "true" : "false") +
                  R"(,"udp":true,"fw":)" + std::to_string(fw) + R"(,"fh":)" + std::to_string(fh) + "}";
    if (!ws_send(*t, 1, auth)) return VE_RETRY;
    SecureZeroMemory(auth.data(), auth.size());

    std::atomic<bool> done{false};
    std::thread tx([&] {
        std::unique_lock g(v.qm);
        while (!done) {
            v.qc.wait(g, [&] { return done || !v.out.empty(); });
            auto batch = std::move(v.out);
            v.out.clear();
            g.unlock();
            for (auto& o : batch) if (!done && !ws_send(*t, 1, View::json(o))) break;
            g.lock();
        }
    });
    // Tay cầm cắm vào máy này: gửi sang PC kia khi cửa sổ đang ở trước mặt, rời cửa sổ thì nhả hết nút
    std::thread pads([&] {
        vigem::Report r, was{};
        for (DWORD slot = 4; !done; Sleep(slot < 4 ? 8 : 500)) {
            bool front = g_test || GetForegroundWindow() == v.hwnd;
            if (slot == 4) {  // hỏi chỗ trống tốn vài ms nên chỉ dò mỗi nửa giây
                for (slot = 0; slot < 4 && !pad_read(slot, r);) slot++;
                if (slot == 4 || !v.live) { slot = 4; continue; }
                view_note(v, L"Tay cầm của máy này đang điều khiển PC kia");
            }
            bool have = pad_read(slot, r);
            if (!have) slot = 4;
            if (!have || !front) r = {};
            if (memcmp(&r, &was, sizeof r)) was = r, v.push('p', r.buttons, 0, pad_msg(r));
        }
    });
    int op = 0, end = VE_RETRY;
    string m, dark;  // dark: PC kia nói vì sao chưa có hình
    // Hình tới bằng hai đường: luồng này (TCP) và luồng của UdpVideo. PC đổi đường thì bắt đầu lại bằng khung khoá.
    std::mutex fm;  // các biến dưới
    int bad = 0;
    int64_t n = 0;
    ULONGLONG asked = GetTickCount64();
    bool need_key = true;
    double shape = 0;  // tỉ lệ hình đang hiện; 0 = chưa có hình
    std::unique_ptr<UdpVideo> uv;
    auto video = [&](const string& f, bool udp) {  // false: không giải mã nổi nữa
        std::lock_guard g(fm);
        ULONGLONG now = GetTickCount64();
        if (!udp && uv && now < uv->seen + 300) return true;  // khung cũ còn kẹt trong TCP từ trước khi PC chuyển sang UDP
        if (udp != v.udp) v.udp = udp, need_key = true;
        if (need_key && !(f[0] & 1)) {
            if (now - asked > 500) asked = now, v.say(R"({"t":"key"})");
            return true;
        }
        if (!v.play.feed(f.data() + 1, f.size() - 1, f[0] & 2, n++ * 166667)) {
            need_key = true, asked = now, v.say(R"({"t":"key"})");
            return ++bad < 5;  // mất card đồ hoạ (đổi driver, rút dock) thì nối lại
        }
        need_key = false, bad = 0;
        RECT c = v.play.crop;
        double a = (double)(c.right - c.left) / std::max<LONG>(1, c.bottom - c.top);
        if (std::abs(a - shape) > 0.02) shape = a, PostMessageW(v.hwnd, WM_APP_VIEW, VM_LIVE, 0);  // hình đầu tiên, hoặc đổi sang màn hình dáng khác
        v.frames++, v.bytes += f.size();
        return true;
    };
    while (ws_read(*t, op, m)) {
        if (op == 2 && m.size() > 1 && m[0] == SOUND) {
            if (g_test) {  // chạy thử: ghi ra file để so, loa chỉ phát im lặng
                std::ofstream(std::filesystem::path(g_dir + L"\\sound.raw"), std::ios::binary | std::ios::app).write(&m[1], m.size() - 1);
                std::fill(m.begin() + 1, m.end(), '\0');
            }
            if (g_sound) v.speaker.play(&m[1], m.size() - 1);
            v.bytes += m.size();
            continue;
        }
        if (op == 2 && m.size() > 1) {
            if (!video(m, false)) break;
            continue;
        }
        string ty, x;
        double d;
        if (op != 1 || !jstr(m, "t", ty)) continue;
        if (ty == "hello") {
            string all = used;
            for (auto& a : jlist(m, "addrs")) if (a != used && !addr_norm(a).empty()) all += "," + a;
            {
                std::lock_guard g(v.im);
                if (jstr(m, "token", x) && x.size() == 64) v.pc.token = x;
                if (jstr(m, "name", x) && !x.empty()) v.pc.name = x;
                v.pc.cert = h, v.pc.addrs = all;
            }
            SecureZeroMemory(v.pass.data(), v.pass.size());
            v.pass.clear();
            remember_pc(v.snap());
            v.live = true;
            go(wall_fetch, v.snap());
            logf("Đang điều khiển PC %s (%s)", utf8(v.who()).c_str(), used.c_str());
            if (size_t p = jfind(m, "udp"); p != string::npos && jstr(m.substr(p), "key", x) && jnum(m.substr(p), "sid", d)) {
                BYTE key[32];
                DWORD kn = sizeof key;
                if (CryptStringToBinaryA(x.c_str(), 0, CRYPT_STRING_BASE64, key, &kn, nullptr, nullptr) && kn == sizeof key)
                    uv = std::make_unique<UdpVideo>(s, key, (uint32_t)d, [&](const string& f) { if (!video(f, true)) shutdown(s, SD_BOTH); },
                                                    [&] { v.say(R"({"t":"key"})"); });
                SecureZeroMemory(key, sizeof key);
            }
        } else if (ty == "pong") {
            std::lock_guard g(v.im);
            if (jnum(m, "c", d)) v.ping = (int)std::max(0.0, (double)GetTickCount64() - d);
            jstr(m, "enc", v.enc);
            auto ints = [&](const char* k, int* o, int cnt) {
                size_t p = jfind(m, k);
                if (p == string::npos || m[p] != '[') return;
                const char* c = m.c_str() + p + 1;
                for (int i = 0; i < cnt; i++, c = strchr(c, ',') ? strchr(c, ',') + 1 : c) o[i] = atoi(c);
            };
            int sz[2] = {};
            ints("size", sz, 2), ints("q", v.q, 4), ints("disp", v.disp, 2);
            v.vw = sz[0], v.vh = sz[1];
            string why;
            jstr(m, "dark", why);
            if (why != dark) dark = why, v.status = why.empty() ? L"Đang kết nối…" : wide(why), PostMessageW(v.hwnd, WM_APP_VIEW, VM_DARK, !why.empty());
        } else if (ty == "clip") {
            if (g_clip) clip_recv(m);
        } else if (ty == "file") {  // PC kia gửi file sang: tải về ở luồng riêng
            string id, name;
            if (auto me = v.weak_from_this().lock(); me && jstr(m, "id", id) && jstr(m, "name", name)) go(view_download, me, id, name);
        } else if (ty == "nopad") {
            view_note(v, L"PC kia chưa cài ViGEmBus nên chưa nhận được tay cầm");
        } else if (ty == "badlogin") {
            end = VE_LOGIN;
            break;
        } else if (ty == "noaccount") {
            end = VE_FAIL, why = L"PC kia chưa có tài khoản. Mở Remote Desk trên PC đó và bấm \"Tạo tài khoản\".";
            break;
        } else if (ty == "locked") {
            end = VE_FAIL, why = L"Nhập sai quá nhiều lần nên PC kia tạm khoá máy này. Thử lại sau vài phút.";
            break;
        }
    }
    uv.reset();  // dừng luồng UDP trước khi các biến ở trên hết hiệu lực
    if (bad >= 5 && !shape && !was_live)  // chưa từng có hình: máy này không giải mã được
        end = VE_FAIL, why = L"Card đồ hoạ của máy này không giải mã được hình. Cập nhật driver, hoặc mở https://" + wide(used) + L" bằng Edge hay Chrome.";
    if (op == 8 && m.size() >= 2) {
        int code = (uint8_t)m[0] << 8 | (uint8_t)m[1];
        if (code == 4000) end = VE_FAIL, why = L"Một thiết bị khác vừa kết nối tới PC kia.";
        if (code == 4001) end = VE_FAIL, why = L"PC kia đã ngắt kết nối.";
    }
    v.live = false, v.udp = false;
    {
        std::lock_guard g(v.qm);  // đổi done ngoài khoá thì tx có thể lỡ lời gọi dậy và ngủ mãi: cửa sổ đứng ở "Đang kết nối…"
        done = true;
    }
    v.qc.notify_all();
    shutdown(s, SD_BOTH);
    tx.join(), pads.join();
    std::lock_guard g(v.qm);
    v.out.clear();
    return end;
}
static void view_thread(std::shared_ptr<View> v) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring why;
    int end = VE_RETRY;
    for (bool was = false; !v->stop && end == VE_RETRY;) {
        if (!SendMessageW(v->hwnd, WM_APP_VIEW, VM_OPEN, 0)) {
            why = L"Máy này không mở được card đồ hoạ để giải mã hình.", end = VE_FAIL;
            break;
        }
        uint64_t f0 = v->frames;
        end = view_session(*v, why, was);
        was |= v->frames != f0;
        if (v->stop || end != VE_RETRY) break;
        SendMessageW(v->hwnd, WM_APP_VIEW, VM_LOST, 0);
        for (int i = 0; i < 20 && !v->stop; i++) Sleep(100);
    }
    if (!v->stop) {
        if (end == VE_FAIL) view_status(*v, why), logf("Điều khiển PC: %s", utf8(why).c_str());
        SendMessageW(v->hwnd, WM_APP_VIEW, VM_END, end);
    }
    CoUninitialize();
}

static void view_clip(View& v) {  // chuột game: nhốt con trỏ trong hình để không bấm nhầm ra ngoài
    RECT r{};
    if (v.game && v.live && GetFocus() == v.video && IsWindowVisible(v.video)) {
        GetClientRect(v.video, &r);
        MapWindowPoints(v.video, nullptr, (POINT*)&r, 2);
        ClipCursor(&r);
    } else ClipCursor(nullptr);
}
static void view_layout(View& v) {
    RECT r;
    GetClientRect(v.hwnd, &r);
    int b = v.bar ? S(VIEW_BAR) : 0, dpi = GetDpiForWindow(g_hwnd), x = 8, right = MulDiv(r.right, 96, dpi) - 8;
    // toàn màn hình: thanh hiện ra thì đẩy hình xuống chứ không co lại, hình không nhảy cỡ
    if (v.video) MoveWindow(v.video, 0, b, r.right, std::max<int>(1, v.full ? r.bottom : r.bottom - b), TRUE);
    HWND close = GetDlgItem(v.hwnd, ID_VCLOSE);  // chỉ khi toàn màn hình: cửa sổ thường đã có nút đóng của Windows
    for (int id : {ID_VROT, ID_VFULL, ID_VGAME, ID_VSOUND, ID_VQUAL}) {
        HWND c = GetDlgItem(v.hwnd, id);
        wchar_t t[64] = L"";
        GetWindowTextW(c, t, 64);
        std::wstring s = tool_text(id, t);
        int w = s.empty() ? 36 : MulDiv(text_size(s, F_BODY).cx, 96, dpi) + 44;
        place(c, x, 7, w, 30), x += w + 4;
    }
    if (v.full) place(close, right - 36, 7, 36, 30), right -= 44;
    place(v.info, x + 8, 14, std::max(0, right - x - 12), 18);
    for (auto& c : g_ctls) if (c.parent == v.hwnd) ShowWindow(c.h, v.bar && (c.h != close || v.full) ? SW_SHOWNA : SW_HIDE);
    view_clip(v);
    InvalidateRect(v.hwnd, nullptr, FALSE);
}
static void view_hint(View& v, const wchar_t* s) {  // cách thoát: hiện ngay trên thanh công cụ, toàn màn hình thì giữ thanh thêm 5 giây
    v.bar_until = GetTickCount64() + (g_test ? 500 : 5000);
    view_note(v, s);
    set_text(v.info, s);
}
static void view_release(View& v) {  // mất focus: thả mọi phím và nút đang giữ, không để kẹt trên PC kia
    for (UINT k : v.keys) v.key(key_name(k), false);
    for (auto& b : v.buttons) v.key(b, false);
    v.keys.clear(), v.buttons.clear();
}
static void view_title(View& v, const std::wstring& stat = L"") {  // stat: thông số, khi cửa sổ hẹp không còn chỗ trên thanh công cụ
    set_text(v.hwnd, v.who() + (v.game ? L" - Ctrl+Alt+Shift+M: thả chuột" : stat.empty() ? L"" : L" - " + stat));
}
static void view_game(View& v, bool on) {
    v.game = on;
    RAWINPUTDEVICE rd{1, 2, (DWORD)(on ? 0 : RIDEV_REMOVE), on ? v.video : nullptr};  // độ dời thật của chuột, không qua gia tốc con trỏ
    RegisterRawInputDevices(&rd, 1, sizeof rd);
    SetWindowTextW(v.b_game, on ? L"Chuột game: bật" : L"Chuột game: tắt");
    InvalidateRect(v.b_game, nullptr, FALSE);
    view_title(v);
    view_clip(v);
    if (on) view_hint(v, L"Ctrl+Alt+Shift+M: thả chuột");
}
static void view_full(View& v, bool on) {
    DWORD st = GetWindowLongW(v.hwnd, GWL_STYLE);
    v.full = on, v.bar = true;
    if (on) {
        v.wp.length = sizeof v.wp;
        GetWindowPlacement(v.hwnd, &v.wp);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(v.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        RECT r = mi.rcMonitor;
        if (g_test) OffsetRect(&r, 20000, 0);
        SetWindowLongW(v.hwnd, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(v.hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    } else {
        SetWindowLongW(v.hwnd, GWL_STYLE, st | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(v.hwnd, &v.wp);
        SetWindowPos(v.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
    }
    SetWindowTextW(v.b_full, on ? L"Thu nhỏ" : L"Toàn màn hình");
    view_layout(v);
    if (on) view_hint(v, L"Ctrl+Alt+Shift+F: thoát toàn màn hình. Chạm chuột mép trên để hiện lại thanh này");
}
static void view_fit(View& v) {  // cửa sổ thường: ôm vừa hình (lúc có hình đầu tiên, lúc xoay), không lòi khỏi màn hình
    if (v.full || IsZoomed(v.hwnd) || !v.play.crop.right) return;
    int w = v.play.crop.right - v.play.crop.left, h = v.play.crop.bottom - v.play.crop.top, b = S(VIEW_BAR);
    if (v.rot & 1) std::swap(w, h);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(v.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT a = mi.rcWork, cur, rc{};
    double k = std::min({(a.right - a.left) * 0.85 / w, ((a.bottom - a.top) * 0.9 - b) / h, 1.0});
    rc.right = std::max<LONG>((LONG)(w * k), S(VIEW_MIN)), rc.bottom = (LONG)(h * k) + b;
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(v.hwnd));
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    GetWindowRect(v.hwnd, &cur);
    int x = (cur.left + cur.right - ww) / 2, y = (cur.top + cur.bottom - wh) / 2;
    if (!g_test) x = std::clamp(x, (int)a.left, std::max((int)a.left, (int)a.right - ww)), y = std::clamp(y, (int)a.top, std::max((int)a.top, (int)a.bottom - wh));
    SetWindowPos(v.hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
}
static void view_rotate(View& v) {
    v.rot = (v.rot + 1) & 3;
    v.play.redraw(v.rot);
    view_fit(v);
    if (v.live) remember_pc(v.snap());  // lần sau vào PC này vẫn xoay như vậy
}
// Phím bấm trong cửa sổ. true: đã gửi sang PC kia (hoặc là phím tắt của app), Windows máy này không xử lý nữa.
static bool view_key(View& v, UINT vk, bool down) {
    auto held = [&](UINT a, UINT b) { return std::find_if(v.keys.begin(), v.keys.end(), [&](UINT k) { return k == a || k == b; }) != v.keys.end(); };
    if (down && held(VK_LCONTROL, VK_RCONTROL) && held(VK_LMENU, VK_RMENU) && held(VK_LSHIFT, VK_RSHIFT)) {
        int id = vk == 'R' ? ID_VROT : vk == 'F' ? ID_VFULL : vk == 'M' ? ID_VGAME : vk == 'Q' ? ID_VCLOSE : 0;
        if (id) return PostMessageW(v.hwnd, WM_COMMAND, id, 0), true;
    }
    bool was = std::find(v.keys.begin(), v.keys.end(), vk) != v.keys.end();
    if (!down && !was) return true;  // phím nhả của phím tắt
    if (down && !was) v.keys.push_back(vk);
    if (!down) std::erase(v.keys, vk);
    v.key(key_name(vk), down);
    return true;
}
// Móc bàn phím khi cửa sổ đang được chọn: phím Windows, Alt+Tab, Alt+F4 cũng sang PC kia. Đứng trước cả bộ gõ tiếng Việt của
// máy này, nên chữ có dấu do bộ gõ trên PC kia lo. Móc thấy phím của cả máy: cửa sổ không ở trước mặt thì tuyệt đối không đụng tới.
static LRESULT CALLBACK view_hook(int code, WPARAM wp, LPARAM lp) {
    auto k = (KBDLLHOOKSTRUCT*)lp;
    if (code == HC_ACTION && g_view && g_view->live && GetForegroundWindow() == g_view->hwnd && view_key(*g_view, k->vkCode, wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) return 1;
    return CallNextHookEx(nullptr, code, wp, lp);
}
static std::vector<std::wstring> dropped(HDROP d) {  // file kéo thả vào cửa sổ
    std::vector<std::wstring> f;
    for (UINT i = 0, n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0); i < n; i++) {
        std::wstring b(DragQueryFileW(d, i, nullptr, 0) + 1, 0);
        b.resize(DragQueryFileW(d, i, b.data(), (UINT)b.size()));
        f.push_back(b);
    }
    DragFinish(d);
    return f;
}
static LRESULT CALLBACK video_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    View* v = g_view.get();
    if (!v || v->video != h) return DefWindowProcW(h, msg, wp, lp);
    auto point = [&](int cx, int cy) {  // điểm trong vùng hình -> 0..1 trên màn hình PC kia
        RECT r;
        GetClientRect(h, &r);
        RECT d = v->play.shown(r.right, r.bottom);
        double x = (cx - (d.left + d.right) / 2.0) / std::max<LONG>(1, d.right - d.left), y = (cy - (d.top + d.bottom) / 2.0) / std::max<LONG>(1, d.bottom - d.top);
        unrotate(x, y, v->rot);
        v->push('m', std::clamp(x + 0.5, 0.0, 1.0), std::clamp(y + 0.5, 0.0, 1.0));
    };
    auto button = [&](const char* name, bool down) {
        if (!v->game) point((short)LOWORD(lp), (short)HIWORD(lp));
        if (down && !g_test) SetFocus(h);
        if (down) SetCapture(h), v->buttons.push_back(name);
        else std::erase(v->buttons, name);
        if (v->buttons.empty()) ReleaseCapture();
        v->key(name, down);
        return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
    };
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_DROPFILES: {
        auto f = dropped((HDROP)wp);
        if (v->live) go(view_upload, v->shared_from_this(), f);  // chưa đăng nhập xong thì chưa biết đúng PC kia
        return 0;
    }
    case WM_PAINT: ValidateRect(h, nullptr), v->play.redraw(); return 0;
    case WM_SIZE: v->play.redraw(), view_clip(*v); return 0;
    case WM_SETCURSOR:  // con trỏ của PC kia đã có trong hình
        if (!v->live || LOWORD(lp) != HTCLIENT || (g_arrow && !v->game)) break;
        SetCursor(nullptr);
        return TRUE;
    case WM_MOUSEMOVE: {
        int y = (short)HIWORD(lp);
        if (v->full && !g_panel && !v->game && v->buttons.empty() && v->bar != (v->bar ? y < S(24) || GetTickCount64() < v->bar_until : y <= 0))  // chạm mép trên: hiện thanh
            v->bar = !v->bar, view_layout(*v);
        if (!v->game) point((short)LOWORD(lp), y);
        return 0;
    }
    case WM_INPUT: {
        RAWINPUT ri;
        UINT n = sizeof ri;
        if (v->game && GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &n, sizeof(RAWINPUTHEADER)) != (UINT)-1 && ri.header.dwType == RIM_TYPEMOUSE &&
            !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (ri.data.mouse.lLastX || ri.data.mouse.lLastY)) {
            double x = ri.data.mouse.lLastX, y = ri.data.mouse.lLastY;
            unrotate(x, y, v->rot);
            v->push('r', x, y);
        }
        break;
    }
    case WM_LBUTTONDOWN: return button("LMB", true);
    case WM_LBUTTONUP: return button("LMB", false);
    case WM_RBUTTONDOWN: return button("RMB", true);
    case WM_RBUTTONUP: return button("RMB", false);
    case WM_MBUTTONDOWN: return button("MMB", true);
    case WM_MBUTTONUP: return button("MMB", false);
    case WM_XBUTTONDOWN: return button(HIWORD(wp) == XBUTTON1 ? "X1MB" : "X2MB", true);
    case WM_XBUTTONUP: return button(HIWORD(wp) == XBUTTON1 ? "X1MB" : "X2MB", false);
    case WM_MOUSEWHEEL: v->push('w', 0, GET_WHEEL_DELTA_WPARAM(wp)); return 0;
    case WM_MOUSEHWHEEL: v->push('w', GET_WHEEL_DELTA_WPARAM(wp), 0); return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {  // chỉ tới đây khi không móc được bàn phím
        if (v->hook) return 0;
        UINT vk = (UINT)wp;
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) {  // phân biệt phím trái, phải
            UINT r = MapVirtualKeyW((lp >> 16 & 0xFF) | (lp & (1 << 24) ? 0xE000 : 0), MAPVK_VSC_TO_VK_EX);
            if (r) vk = r;
        }
        view_key(*v, vk, msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        return 0;
    }
    case WM_SYSCHAR: return 0;
    case WM_SETFOCUS:
        if (!v->hook && !g_test) v->hook = SetWindowsHookExW(WH_KEYBOARD_LL, view_hook, GetModuleHandleW(nullptr), 0);
        view_clip(*v);
        return 0;
    case WM_KILLFOCUS:
        if (v->hook) UnhookWindowsHookEx(v->hook), v->hook = nullptr;
        view_release(*v);
        ClipCursor(nullptr);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
// ---- Bảng Chất lượng: bật ra dưới nút, chọn mức nào thì PC kia phát lại ngay mức đó ----
enum { VG_RES = 10, VG_FPS, VG_RATE, VG_HEVC, VG_DISP, VG_CLIP, VG_ARROW, VG_END };  // nhóm phân đoạn, sau các nhóm của cửa sổ chính
constexpr int PANEL_W = 316;
static HWND h_panelinfo;
static void panel_sync(View& v) {  // mức PC kia đang dùng
    if (!g_panel) return;
    int q[4], disp;
    std::wstring s;
    {
        std::lock_guard g(v.im);
        std::copy(v.q, v.q + 4, q), disp = v.disp[0];
        if (v.vw) s = L"Đang nhận " + std::to_wstring(v.vw) + L"×" + std::to_wstring(v.vh) + (q[3] == 1 ? L" HEVC, " : L" H.264, ") + v.mbps + (v.udp ? L" Mbps, qua UDP" : L" Mbps, qua TCP");
    }
    set_sel(VG_RES, pick(RES_W, 4, q[0], -1), q[0], L" px"), set_sel(VG_FPS, pick(FPS_V, 4, q[1], -1), q[1]), set_sel(VG_RATE, pick(RATE_V, 5, q[2], -1), q[2]);
    set_sel(VG_HEVC, q[3]), set_sel(VG_DISP, disp), set_sel(VG_CLIP, g_clip), set_sel(VG_ARROW, g_arrow);
    set_text(h_panelinfo, s);
}
static void panel_pick(View& v, int grp, int i) {
    auto quality = [&](const char* k, int val, int& now) {
        {
            std::lock_guard g(v.im);
            now = val;  // sáng ngay, không chờ PC kia báo lại
        }
        v.say(string(R"({"t":"quality",")") + k + "\":" + std::to_string(val) + "}");
    };
    if (grp == VG_RES) quality("w", RES_W[i], v.q[0]);
    if (grp == VG_FPS) quality("fps", FPS_V[i], v.q[1]);
    if (grp == VG_RATE) quality("mbps", RATE_V[i], v.q[2]);
    if (grp == VG_HEVC) quality("hevc", i, v.q[3]);
    if (grp == VG_DISP) quality("disp", i, v.disp[0]);
    if (grp == VG_CLIP && g_clip != (i == 1)) {
        g_clip = i == 1;
        v.say(string(R"({"t":"clip","on":)") + (g_clip ? "1}" : "0}"));
    }
    if (grp == VG_ARROW) g_arrow = i == 1;
    if (grp >= VG_CLIP) save_settings();
    panel_sync(v);
}
static LRESULT CALLBACK panel_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: buffered_paint(h, [](HDC, RECT) {}); return 0;
    case WM_DRAWITEM: draw_item((DRAWITEMSTRUCT*)lp); return TRUE;
    case WM_CTLCOLORSTATIC:
        if (LRESULT r = ctl_color(wp, lp)) return r;
        break;
    case WM_ACTIVATE:  // bấm ra ngoài thì đóng
        if (LOWORD(wp) == WA_INACTIVE) PostMessageW(h, WM_CLOSE, 0, 0);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == IDCANCEL) DestroyWindow(h);  // Esc
        else if (LOWORD(wp) == IDOK) press_focused();
        else if (int id = LOWORD(wp) - ID_SEG; g_view && id >= VG_RES * 10 && id < VG_END * 10) panel_pick(*g_view, id / 10, id % 10);
        return 0;
    case WM_DESTROY:
        std::erase_if(g_ctls, [h](const Ctl& c) { return c.parent == h; });
        std::erase_if(g_segs, [h](const Seg& s) { return s.parent == h; });
        for (int i = VG_RES; i < VG_END; i++) g_segtitle[i] = nullptr;
        g_panel = h_panelinfo = nullptr;
        if (HWND v = view_hwnd()) InvalidateRect(GetDlgItem(v, ID_VQUAL), nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void panel_open(View& v) {
    int disps;
    {
        std::lock_guard g(v.im);
        disps = std::min(v.disp[1], 8);
    }
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(hi, L"RemoteDeskPanel", &wc)) {
        wc = {sizeof wc};
        wc.style = CS_DROPSHADOW, wc.lpfnWndProc = panel_proc, wc.hInstance = hi, wc.lpszClassName = L"RemoteDeskPanel";
        wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
        RegisterClassExW(&wc);
    }
    view_release(v);  // phím bấm từ giờ là của bảng này
    g_panel = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_COMPOSITED, L"RemoteDeskPanel", L"Chất lượng", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 10, 10, v.hwnd, nullptr, hi, nullptr);
    if (!g_panel) return;
    int y = 14;
    constexpr int L = 16, W = PANEL_W - 2 * L, HALF = (W - 12) / 2;
    auto group = [&](int grp, const wchar_t* name, const std::vector<std::wstring>& items, int x, int w) {
        g_segname[grp] = name;
        g_segtitle[grp] = label(name, x, y, w, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_panel);
        segmented(grp, items, x, y + 21, w, g_panel);
    };
    group(VG_RES, L"Độ phân giải", {L"720p", L"1080p", L"1440p", L"Gốc"}, L, W), y += 65;
    group(VG_FPS, L"Khung hình mỗi giây", {L"30", L"60", L"90", L"120"}, L, W), y += 65;
    group(VG_RATE, L"Bitrate, Mbps", {L"5", L"10", L"20", L"30", L"50"}, L, W), y += 65;
    static const bool hevc = Player::find(true);
    std::vector<std::wstring> d;  // màn hình của PC kia; nhiều hơn 3 thì cần cả hàng
    for (int i = 0; i < disps; i++) d.push_back(!i ? L"Chính" : L"Thứ " + std::to_wstring(i + 1));
    if (hevc) group(VG_HEVC, L"Mã hoá", {L"H.264", L"HEVC"}, L, HALF);
    if (disps > 3 && hevc) y += 65;
    if (disps > 1) group(VG_DISP, L"Màn hình", d, disps > 3 || !hevc ? L : L + HALF + 12, disps > 3 ? W : HALF);
    if (disps > 1 || hevc) y += 65;
    group(VG_CLIP, L"Chép dán chung", {L"Tắt", L"Bật"}, L, HALF);
    group(VG_ARROW, L"Con trỏ của máy này", {L"Ẩn", L"Hiện"}, L + HALF + 12, HALF), y += 66;
    h_panelinfo = label(L"", L, y, W, 17, F_CAPTION, R_SLATE, R_CANVAS, SS_LEFT | SS_ENDELLIPSIS, g_panel);
    label(L"Phím tắt: giữ Ctrl+Alt+Shift rồi bấm R để xoay, F toàn màn hình, M chuột game, Q ngắt.", L, y + 20, W, 34, F_CAPTION, R_SLATE, R_CANVAS, SS_LEFT, g_panel);
    y += 66;
    panel_sync(v);
    layout();
    DWORD round = 2;  // DWMWCP_ROUND: Windows 11 bo góc và đổ bóng
    DwmSetWindowAttribute(g_panel, 33, &round, sizeof round);
    apply_theme();
    HWND b = GetDlgItem(v.hwnd, ID_VQUAL);
    RECT r;
    GetWindowRect(b, &r);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(v.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int px = r.left, py = r.bottom + S(9), w = S(PANEL_W), h = S(y);
    if (!g_test) px = std::min(px, (int)mi.rcWork.right - w), py = std::min(py, std::max((int)mi.rcMonitor.top, (int)mi.rcMonitor.bottom - h));
    SetWindowPos(g_panel, nullptr, px, py, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(g_panel, g_test ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!g_test) SetFocus(GetDlgItem(g_panel, ID_SEG + VG_RES * 10 + std::max(0, g_sel[VG_RES])));
    InvalidateRect(b, nullptr, FALSE);
}
static void clip_changed() {  // clipboard máy này vừa đổi: gửi cho phiên nào đang dùng chép dán chung
    bool out = g_clip && g_view && g_view->live, in;
    {
        std::lock_guard g(g_cmu);
        in = g_current && g_current->clip;
    }
    if (!out && !in) return;
    string s = clip_get();
    if (s.empty() || s.size() > CLIP_MAX || s == g_clip_last) return;
    g_clip_last = s;
    string m = clip_msg(s);
    if (out) g_view->say(m);
    if (in) go([m] {  // gửi có thể chờ luồng hình
        std::lock_guard g(g_cmu);
        if (g_current && g_current->clip) ws_send(g_current->t, 1, m);
    });
}
static void pc_connect(Pc pc, const wchar_t* err = nullptr);
static LRESULT CALLBACK view_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto keep = g_view;  // giữ sống tới hết hàm, kể cả khi cửa sổ bị đóng ở giữa
    View* v = keep.get();
    if (!v || v->hwnd != h) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:
        buffered_paint(h, [v](HDC m, RECT cr) {
            RECT r = cr;
            if (v->bar) r.top = S(VIEW_BAR);
            FillRect(m, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
            std::lock_guard g(v->im);
            center_note(m, r, v->status);
        });
        return 0;
    case WM_DRAWITEM: draw_item((DRAWITEMSTRUCT*)lp); return TRUE;
    case WM_CTLCOLORSTATIC:
        if (LRESULT r = ctl_color(wp, lp)) return r;
        break;
    case WM_SIZE: view_layout(*v); return 0;
    case WM_MOVE: view_clip(*v); return 0;
    case WM_SETFOCUS: SetFocus(v->video); return 0;
    case WM_NCACTIVATE:  // bảng Chất lượng đang mở vẫn là của cửa sổ này: thanh tiêu đề không mờ đi
        if (g_panel) wp = TRUE;
        break;
    case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = {S(VIEW_MIN + 16), S(240)}; return 0;
    case WM_TIMER: {
        v->say(R"({"t":"ping","c":)" + std::to_string(GetTickCount64()) + "}");
        uint64_t f = v->frames, b = v->bytes;
        std::wstring s;
        v->mbps = mbps_text(b - v->pb);
        if (v->live) {
            std::lock_guard g(v->im);
            s = GetTickCount64() < v->note_until ? v->note : std::to_wstring(f - v->pf) + L" khung/s, " + std::to_wstring(v->ping) + L" ms";
        }
        v->pf = f, v->pb = b;
        panel_sync(*v);
        RECT r;
        GetClientRect(v->info, &r);
        bool room = text_size(s, F_CAPTION).cx <= r.right;
        set_text(v->info, room ? s : L"");
        view_title(*v, room ? L"" : s);
        if (v->full && v->bar && !g_panel && GetTickCount64() > v->bar_until) {  // toàn màn hình: chuột không ở trên thanh thì ẩn thanh
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            GetClientRect(h, &r);
            r.bottom = S(VIEW_BAR);
            if (v->game || !PtInRect(&r, p)) v->bar = false, view_layout(*v);
        }
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_VROT: view_rotate(*v); break;
        case ID_VFULL: view_full(*v, !v->full); break;
        case ID_VGAME: view_game(*v, !v->game); break;
        case ID_VQUAL: {
            bool shut = std::exchange(g_panel_shut, false);
            if (g_panel) DestroyWindow(g_panel);
            else if (v->live && !shut) panel_open(*v);
            break;
        }
        case ID_VSOUND:
            g_sound = !g_sound;
            v->say(string(R"({"t":"audio","on":)") + (g_sound ? "1}" : "0}"));  // tắt thì PC kia thôi gửi, đỡ tốn mạng
            SetWindowTextW(v->b_sound, g_sound ? L"Tiếng: bật" : L"Tiếng: tắt");
            InvalidateRect(v->b_sound, nullptr, FALSE);
            save_settings();
            break;
        case ID_VCLOSE: DestroyWindow(h); return 0;
        }
        if (GetForegroundWindow() == h) SetFocus(v->video);  // bấm nút xong trả bàn phím về cho hình
        return 0;
    case WM_APP_VIEW:
        if (wp == VM_OPEN) {  // mỗi lần nối dùng cửa sổ hình mới: một cửa sổ chỉ gắn được một swap chain
            HWND old = v->video;
            HWND x = CreateWindowExW(0, L"RemoteDeskVideo", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10, h, nullptr, GetModuleHandleW(nullptr), nullptr);
            DragAcceptFiles(x, TRUE);  // kéo file thả vào hình: gửi sang PC kia
            v->play.rot = v->rot;
            bool ok = v->play.open(x);
            v->video = x, v->seen = false;
            if (old) DestroyWindow(old);
            view_layout(*v);
            return ok;
        }
        if (wp == VM_DARK) {  // PC kia không cho chụp màn hình: cất hình cuối, hiện lý do; có lại thì hiện hình
            ShowWindow(v->video, lp || !v->seen ? SW_HIDE : SW_SHOWNA);
            if (!lp && GetForegroundWindow() == h) SetFocus(v->video);
            view_clip(*v);  // đang chơi bằng chuột game: chưa có hình thì thả chuột ra để bấm được thanh công cụ
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if (wp == VM_LIVE) {
            v->seen = true;
            view_title(*v);
            view_fit(*v);
            v->play.redraw();
            ShowWindow(v->video, SW_SHOWNA);
            if (v->game) view_game(*v, true);  // nối lại: đăng ký chuột cho cửa sổ hình mới
            if (GetForegroundWindow() == h) SetFocus(v->video);
            SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);  // xem phim, họp: màn hình máy này không tự tắt
            g_clip_last.clear(), clip_changed();                           // chữ đã chép từ trước khi kết nối cũng dán được bên kia
            return 0;
        }
        if (wp == VM_LOST || wp == VM_END) {
            if (g_panel) DestroyWindow(g_panel);
            if (v->video) ShowWindow(v->video, SW_HIDE);
            view_clip(*v);
            SetThreadExecutionState(ES_CONTINUOUS);
        }
        if (wp == VM_LOST) view_status(*v, L"Mất kết nối, đang nối lại…");
        if (wp == VM_END && (lp == VE_LOGIN || lp == VE_CERT)) {
            Pc pc = v->snap();
            std::wstring who = v->who();
            DestroyWindow(h);
            if (lp == VE_LOGIN) pc_connect(pc, L"Sai tên hoặc mật khẩu, hoặc PC kia đã đổi tài khoản.");
            else if (MessageBoxW(g_hwnd, (L"Chứng chỉ của " + who + L" khác lần trước. Thường do PC đó chuyển sang mạng khác hoặc mới cài lại Windows.\n\n"
                                          L"Chỉ đồng ý nếu đúng là PC của bạn; nếu không, có thể có máy giả mạo để lấy mật khẩu.\n\nTin chứng chỉ mới và đăng nhập lại?").c_str(),
                                 L"Chứng chỉ đã đổi", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
                pc.cert.clear(), pc.token.clear(), pc_connect(pc);
        }
        return 0;
    case WM_DESTROY:
        v->stop = true;
        if (v->hook) UnhookWindowsHookEx(v->hook), v->hook = nullptr;
        if (v->game) view_game(*v, false);
        ClipCursor(nullptr);
        SetThreadExecutionState(ES_CONTINUOUS);
        {
            std::lock_guard g(v->sm);
            if (v->s != INVALID_SOCKET) shutdown(v->s, SD_BOTH);  // luồng mạng đang chờ đọc: cho nó thoát
        }
        std::erase_if(g_ctls, [h](const Ctl& c) { return c.parent == h; });
        g_view.reset();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void view_open(const Pc& pc, const string& pass) {
    if (g_view) DestroyWindow(g_view->hwnd);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    if (!GetClassInfoExW(hi, L"RemoteDeskView", &wc)) {
        for (auto [name, proc] : {std::pair{L"RemoteDeskView", &view_proc}, std::pair{L"RemoteDeskVideo", &video_proc}}) {
            wc = {sizeof wc};
            wc.lpfnWndProc = proc, wc.hInstance = hi, wc.lpszClassName = name;
            wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1)), wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
            RegisterClassExW(&wc);
        }
    }
    RECT o;
    GetWindowRect(g_hwnd, &o);  // cùng màn hình với cửa sổ chính
    auto v = std::make_shared<View>();
    v->pc = pc, v->pass = pass, v->rot = pc.rot;
    g_view = v;
    std::wstring title = L"Đang kết nối tới " + v->who();
    int w = S(960), hh = S(600);
    HWND h = v->hwnd = CreateWindowExW(0, L"RemoteDeskView", title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, (o.left + o.right - w) / 2,
                                       std::max(0, (int)(o.top + o.bottom - hh) / 2), w, hh, nullptr, nullptr, hi, nullptr);
    if (!h) return g_view.reset();
    HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, h, nullptr, hi, nullptr);
    SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, S(280));
    auto tool = [&](int id, const wchar_t* text, const wchar_t* hint) {  // view_layout xếp chỗ
        HWND b = ctl(L"BUTTON", text, BS_OWNERDRAW, 0, 7, 36, 30, id, F_BODY, R_INK, R_CANVAS, h);
        TTTOOLINFOW ti{sizeof ti, TTF_IDISHWND | TTF_SUBCLASS, h, (UINT_PTR)b, {}, nullptr, (LPWSTR)hint};
        SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
        return b;
    };
    tool(ID_VROT, L"Xoay", L"Xoay hình 90 độ (Ctrl+Alt+Shift+R)");
    v->b_full = tool(ID_VFULL, L"Toàn màn hình", L"Ctrl+Alt+Shift+F");
    v->b_game = tool(ID_VGAME, L"Chuột game: tắt", L"Giữ chuột trong hình và gửi độ dời thật của nó, cho game góc nhìn thứ nhất (Ctrl+Alt+Shift+M)");
    v->b_sound = tool(ID_VSOUND, g_sound ? L"Tiếng: bật" : L"Tiếng: tắt", L"Bật, tắt tiếng của PC kia");
    tool(ID_VQUAL, L"Chất lượng", L"Độ phân giải, khung hình, bitrate, chép dán");
    tool(ID_VCLOSE, L"Ngắt kết nối", L"Ngắt kết nối (Ctrl+Alt+Shift+Q)");
    v->info = label(L"", 0, 14, 100, 18, F_CAPTION, R_SLATE, R_CANVAS, SS_RIGHT | SS_ENDELLIPSIS, h);
    layout();
    apply_theme();
    view_layout(*v);
    SetTimer(h, 1, 1000, nullptr);
    ShowWindow(h, g_test ? SW_SHOWNOACTIVATE : SW_SHOW);
    go(view_thread, v);
}

// ---- Hộp đăng nhập PC khác ----
static bool g_pc_go;
static Pc g_pc_new;
static string g_pc_pass;
static void pc_save(HWND dlg) {
    string a = addr_norm(edit_text(g_dlg_edits[0])), u = trim(edit_text(g_dlg_edits[1])), p = edit_text(g_dlg_edits[2]);
    const wchar_t* err = a.empty()              ? L"Nhập địa chỉ PC kia, ví dụ 192.168.1.5 (xem dưới tên máy ở trang Máy tính trên PC đó)."
                         : is_self(a)           ? L"Đây là chính máy này."
                         : u.empty() || p.empty() ? L"Nhập tên và mật khẩu của tài khoản tạo trên PC kia."
                                                : nullptr;
    if (err) return (void)SetWindowTextW(h_dlgerr, err);
    if (Pc t{"", a}; !same_pc(t, g_pc_new)) g_pc_new = t;  // gõ địa chỉ khác: là PC khác, bỏ chứng chỉ đã ghim của PC cũ
    g_pc_new.user = u, g_pc_pass = p, g_pc_go = true;
    DestroyWindow(dlg);
}
static void pc_connect(Pc pc, const wchar_t* err) {  // có khoá thiết bị thì vào thẳng, chưa có thì hỏi tài khoản của PC kia
    if (g_dlg) return;
    if (!pc.token.empty() && !err) return view_open(pc, "");
    g_pc_go = false, g_pc_new = pc;
    open_dialog(L"RemoteDeskAccount", dlg_proc, L"Điều khiển PC khác", DLG_W, DLG_H + 16);
    g_dlg_save = pc_save;
    label(L"Điều khiển PC khác", 28, 22, 304, 44, F_HEAD, R_INK, R_CANVAS, SS_LEFT, g_dlg);
    label(L"Dùng tài khoản Remote Desk tạo trên PC kia. Chỉ cần nhập lần đầu, mật khẩu không được lưu.",
          28, 70, 304, 38, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    const wchar_t* names[] = {L"Địa chỉ PC (IP hoặc tên miền)", L"Tên đăng nhập trên PC kia", L"Mật khẩu"};
    auto to = pc_targets(pc);
    const string val[] = {to.empty() ? "" : to[0], pc.user, ""};
    int focus = -1;
    for (int i = 0; i < 3; i++) {
        int y = 118 + i * 70;
        label(names[i], 28, y, 304, 18, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
        g_dlg_edits.push_back(ctl(L"EDIT", wide(val[i]).c_str(), WS_TABSTOP | ES_AUTOHSCROLL | (i == 2 ? ES_PASSWORD : 0), 44, y + 30, 272, 22,
                                  ID_ACC_EDIT + i, F_BODY, R_INK, R_BTN, g_dlg));
        SendMessageW(g_dlg_edits.back(), EM_LIMITTEXT, i == 2 ? 256 : 253, 0);
        if (focus < 0 && val[i].empty()) focus = i;
    }
    h_dlgerr = label(err ? err : L"", 28, 326, 304, 36, F_SMALL, R_ORANGE, R_CANVAS, SS_LEFT, g_dlg);
    ctl(L"BUTTON", L"Huỷ", WS_TABSTOP | BS_OWNERDRAW, 152, 370, 84, 34, ID_ACC_CANCEL, F_SMALL, R_INK, R_CANVAS, g_dlg);
    ctl(L"BUTTON", L"Kết nối", WS_TABSTOP | BS_OWNERDRAW, 246, 370, 86, 34, ID_ACC_SAVE, F_SMALL, R_BLUE, R_CANVAS, g_dlg);
    run_modal(g_dlg_edits[focus]);
    if (g_pc_go) view_open(g_pc_new, g_pc_pass);  // mở sau khi hộp đóng hẳn, để cửa sổ điều khiển nằm trên cùng
    SecureZeroMemory(g_pc_pass.data(), g_pc_pass.size());
    g_pc_pass.clear();
}

// ---- Lưới máy khác: PC đã đăng nhập trước, rồi PC thấy trong mạng, cuối cùng là ô thêm bằng địa chỉ ----
struct PcRow { Pc pc; bool saved; int up; };  // up: 1 đang bật, 0 không thấy, -1 đang kiểm tra
static std::vector<PcRow> g_pcrows;  // các máy đang hiện, của luồng giao diện
static HWND h_pcs[PC_SHOW], h_pcadd, h_nopc;
static std::map<string, int> g_pcup;  // danh sách địa chỉ -> up (g_pcmu)
static bool pc_saved(int i) { return i < (int)g_pcrows.size() && g_pcrows[i].saved; }
static std::wstring pc_label(const Pc& p) {  // tên máy; chưa biết tên thì địa chỉ, bỏ cổng mặc định
    string a = split(p.addrs + ",", ',')[0];
    if (a.ends_with(":8443")) a.resize(a.size() - 5);
    return wide(p.name.empty() ? a : p.name);
}
static const wchar_t* pc_state(const PcRow& r, bool small) {
    return r.up < 0    ? L"Đang kiểm tra…"
           : !r.up     ? (small ? L"Không thấy" : L"Đang tắt hoặc mất mạng")
           : r.saved   ? L"Đang bật"
           : small     ? L"Chưa đăng nhập"
                       : L"Đang bật, chưa đăng nhập";
}
static void draw_pc(HDC m, int i, int w, int h, bool hot, bool down) {  // i < 0: ô thêm máy
    bool small = w < S(130);
    int sh = S(small ? 71 : 111), pad = S(5);
    const PcRow* r = i >= 0 && i < (int)g_pcrows.size() ? &g_pcrows[i] : nullptr;
    {
        Gdiplus::Graphics g(m);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        float rad = (float)S(9);
        if (r) {
            const Pc& p = r->pc;
            Wall& wl = wall_of(p.cert.empty() ? "?" + p.name + p.addrs : p.cert);
            draw_screen(g, wl, utf8(pc_label(p)), 0, 0, w, sh, false, r->up == 1, P[R_BEZEL]);
            if (hot) rrect(g, 1, 1, w - 2.f, sh - 2.f, rad, CLR_INVALID, down ? mix(P[R_BLUE], RGB(0, 0, 0), 20) : P[R_BLUE], (float)S(2));
            if (hot && r->saved) {  // góc mở menu: kết nối, quên
                Gdiplus::GraphicsPath c;
                round_path(c, (float)(w - pad - S(28)), (float)(pad + S(4)), (float)S(24), (float)S(16), (float)S(4));
                Gdiplus::SolidBrush b(Gdiplus::Color(170, 0, 0, 0));
                g.FillPath(&b, &c);
            }
        } else if (i < 0) {
            rrect(g, 1, 1, w - 2.f, sh - 2.f, rad, hot ? P[R_BTN] : CLR_INVALID, P[hot ? R_BLUE : R_STEEL], 1.25f, !hot);
            Gdiplus::Pen pen(gc(P[R_INK]), S(100) / 80.f);
            float cx = w / 2.f, cy = sh / 2.f, a = (float)S(6);
            g.DrawLine(&pen, cx - a, cy, cx + a, cy);
            g.DrawLine(&pen, cx, cy - a, cx, cy + a);
        }
    }
    const UINT one = DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (r && hot && r->saved) {
        RECT c{w - pad - S(28), pad + S(4), w - pad - S(4), pad + S(20)};
        SelectObject(m, g_font[F_ICON]);
        SetTextColor(m, RGB(255, 255, 255));
        DrawTextW(m, L"\xE712", -1, &c, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    RECT a{S(1), sh + S(7), w, sh + S(27)}, b{S(1), sh + S(27), w, h};
    SelectObject(m, g_font[small ? F_SMALL : F_STRONG]);
    SetTextColor(m, P[R_INK]);
    DrawTextW(m, r ? pc_label(r->pc).c_str() : small ? L"Thêm máy" : L"Thêm bằng địa chỉ", -1, &a, one);
    if (!r) return;
    SelectObject(m, g_font[small ? F_CAPTION : F_SMALL]);
    SetTextColor(m, P[R_SLATE]);
    DrawTextW(m, pc_state(*r, small), -1, &b, one);
}

// Hình nền của PC đã đăng nhập: tải lúc vào máy đó, và một lần mỗi khi mở app mà thấy nó đang bật; cất lại để PC đó tắt vẫn có hình.
static void wall_fetch(Pc pc) {
    Dial d = dial(pc);
    if (!d.t) return;
    string head = http_head(*d.t, "GET /art?id=wall HTTP/1.1\r\nHost: " + d.used + "\r\nX-Token: " + pc.token + "\r\n\r\n");
    size_t len = strtoul(header(head, lower(head), "content-length").c_str(), nullptr, 10);
    if (!head.starts_with("HTTP/1.1 200") || !len || len > 8 << 20) return;  // PC đó để nền màu trơn, hoặc là bản cũ chưa gửi hình nền
    while (d.t->plain.size() < len) if (!d.t->fill()) return;
    string jpg = d.t->plain.substr(0, len);
    if (!pic_decode(jpg)) return;
    std::error_code ec;
    std::filesystem::path to = wall_file(d.cert), tmp = to.wstring() + L".tmp";
    std::filesystem::create_directories(to.parent_path(), ec);
    std::ofstream(tmp, std::ios::binary).write(jpg.data(), jpg.size());
    std::filesystem::rename(tmp, to, ec);
    if (!ec) PostMessageW(g_hwnd, WM_APP_WALL, 0, (LPARAM)new string(d.cert));
}
static void pc_probe_loop() {  // mở thử cổng từng PC đã lưu mỗi 10 giây, chỉ khi đang xem trang đầu
    std::set<string> asked;  // đã xin hình nền; khoá thiết bị bị từ chối cũng thôi, xin lại nhiều lần thì PC kia khoá máy này
    for (auto next = Clock::now();; Sleep(300)) {
        if (g_page != PG_HOME || !IsWindowVisible(g_hwnd) || IsIconic(g_hwnd) || Clock::now() < next) continue;
        std::vector<Pc> all;
        {
            std::lock_guard g(g_pcmu);
            all = g_pcs;
        }
        for (auto& p : all) {
            string used;
            SOCKET s = connect_any(pc_targets(p), used, 2000);
            if (s != INVALID_SOCKET) closesocket(s);
            {
                std::lock_guard g(g_pcmu);
                g_pcup[p.addrs] = s != INVALID_SOCKET;
            }
            if (s != INVALID_SOCKET && !p.token.empty() && !p.cert.empty() && asked.insert(p.cert).second) go(wall_fetch, p);
        }
        next = Clock::now() + std::chrono::seconds(10);
    }
}
static void refresh_pcs() {
    std::vector<PcRow> rows;
    {
        std::lock_guard g(g_pcmu);
        for (auto& p : g_pcs) rows.push_back({p, true, g_lan.count(p.name) ? 1 : g_pcup.count(p.addrs) ? g_pcup[p.addrs] : -1});
        for (auto& [n, a] : g_lan) {
            Pc p{n, a};
            if (std::none_of(g_pcs.begin(), g_pcs.end(), [&](auto& x) { return same_pc(x, p); })) rows.push_back({p, false, 1});
        }
    }
    if (rows.size() > PC_SHOW) rows.resize(PC_SHOW);
    g_pcrows = rows;
    // tới 3 máy thì hình lớn, 2 cột; nhiều hơn thì 3 cột
    int n = (int)rows.size(), cols = n > 3 ? 3 : 2, w = n > 3 ? 104 : 163, gap = n > 3 ? 15 : 16, ch = n > 3 ? 118 : 158, step = n > 3 ? 134 : 177;
    auto at = [&](HWND h, int i) { place(h, GRID_X + i % cols * (w + gap), Y0 + 33 + i / cols * step, w, ch); };
    for (int i = 0; i < PC_SHOW; i++) {
        set_off(h_pcs[i], i >= n);
        if (i >= n) continue;
        at(h_pcs[i], i);
        set_text(h_pcs[i], pc_label(rows[i].pc) + L", " + pc_state(rows[i], false));  // cho trình đọc màn hình
    }
    at(h_pcadd, n);
    set_off(h_nopc, n > 0);
}
static void pc_forget(const Pc& p) {
    if (MessageBoxW(g_hwnd, L"Lần sau điều khiển PC này phải đăng nhập lại.", (L"Quên " + pc_label(p) + L"?").c_str(), MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    {
        std::lock_guard g(g_pcmu);
        std::erase_if(g_pcs, [&](auto& x) { return same_pc(x, p); });
        save_pcs();
    }
    if (!p.cert.empty()) DeleteFileW(wall_file(p.cert).c_str()), g_walls.erase(p.cert);
    refresh_pcs();
}
static void pc_menu(int i, POINT at) {  // chuột phải, nút "…" hoặc Shift+F10 trên một máy trong lưới
    if (i < 0 || i >= (int)g_pcrows.size()) return;
    const PcRow r = g_pcrows[i];  // bản chép: menu đang mở thì danh sách vẫn có thể đổi
    if (at.x == -1) {
        RECT b;
        GetWindowRect(h_pcs[i], &b);
        at = {b.left + S(8), b.top + S(24)};
    }
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Kết nối");
    if (r.saved) AppendMenuW(m, MF_STRING, 2, L"Quên máy này…");
    SetMenuDefaultItem(m, 1, FALSE);
    UINT c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, at.x, at.y, 0, g_hwnd, nullptr);
    DestroyMenu(m);
    if (c == 1) pc_connect(r.pc);
    if (c == 2) pc_forget(r.pc);
}

// ---- Hộp mã QR ghép iPhone ----
constexpr int PAIR_H = 500, QR_X = 60, QR_Y = 128, QR_BOX = 240;
static Qr g_qr;
static LRESULT CALLBACK qr_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:  // ô đen trên thẻ trắng cả khi giao diện tối (camera cần nền sáng), chừa lề 4 ô theo chuẩn
        buffered_paint(h, [](HDC m, RECT) {
            int box = S(QR_BOX), x0 = S(QR_X), y0 = S(QR_Y), cell = box / (g_qr.size + 8), off = (box - cell * g_qr.size) / 2;
            {
                Gdiplus::Graphics g(m);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                rrect(g, (float)x0, (float)y0, (float)box, (float)box, (float)S(12), RGB(255, 255, 255), P[R_HAIR]);
            }
            for (int y = 0; y < g_qr.size; y++)
                for (int x = 0; x < g_qr.size; x++)
                    if (g_qr.at(x, y)) {
                        RECT r{x0 + off + x * cell, y0 + off + y * cell, x0 + off + (x + 1) * cell, y0 + off + (y + 1) * cell};
                        FillRect(m, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    }
        });
        return 0;
    case WM_TIMER:  // iPhone đã dùng mã, hoặc hết 10 phút: tự đóng
        if (!pair_active()) DestroyWindow(h);
        return 0;
    case WM_DRAWITEM: draw_item((DRAWITEMSTRUCT*)lp); return TRUE;
    case WM_CTLCOLORSTATIC:
        if (LRESULT r = ctl_color(wp, lp)) return r;
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_ACC_CANCEL || LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) DestroyWindow(h);  // Enter, Esc
        return 0;
    case WM_DESTROY:
        pair_stop();  // đóng hộp là mã hết hiệu lực
        std::erase_if(g_ctls, [h](const Ctl& c) { return c.parent == h; });
        g_dlg = nullptr;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void pair_dialog() {
    if (g_dlg) return;
    g_qr = qr_make(pair_url(pair_start()));
    open_dialog(L"RemoteDeskPair", qr_proc, L"Ghép iPhone", DLG_W, PAIR_H);
    label(L"Ghép iPhone", 28, 22, 304, 44, F_HEAD, R_INK, R_CANVAS, SS_LEFT, g_dlg);
    label(L"Trên iPhone, mở Remote Desk và bấm \"Quét mã QR\", hoặc quét bằng app Camera. Không cần nhập IP hay mật khẩu.",
          28, 70, 304, 54, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    bool pub = false;
    std::wstring ips;
    for (auto& a : client_addrs()) {
        string ip = a.substr(0, a.rfind(':'));
        pub |= !is_private(ip);
        ips += (ips.empty() ? L"" : L", ") + wide(ip);
    }
    std::wstring note = L"Mã dùng một lần, hết hạn sau 10 phút. Địa chỉ trong mã: " + ips +
                        (pub ? L"." : L". Muốn dùng ở ngoài thì bật \"Từ Internet\" trước rồi mở lại mã.");
    label(note.c_str(), 28, 384, 304, 54, F_SMALL, R_SLATE, R_CANVAS, SS_LEFT, g_dlg);
    HWND done = ctl(L"BUTTON", L"Xong", WS_TABSTOP | BS_OWNERDRAW, 246, 450, 86, 34, ID_ACC_CANCEL, F_SMALL, R_BLUE, R_CANVAS, g_dlg);
    SetTimer(g_dlg, 1, 1000, nullptr);
    run_modal(done);
}

static std::vector<std::wstring> pick_files() {
    std::vector<wchar_t> buf(1 << 16);
    OPENFILENAMEW o{sizeof o};
    o.hwndOwner = g_hwnd, o.lpstrFile = buf.data(), o.nMaxFile = (DWORD)buf.size(), o.lpstrTitle = L"Chọn file gửi tới thiết bị đang kết nối";
    o.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&o)) return {};
    std::wstring dir = buf.data();  // nhiều file: thư mục rồi từng tên, ngăn bằng \0; một file: đường dẫn đầy đủ
    std::vector<std::wstring> v;
    for (const wchar_t* f = buf.data() + dir.size() + 1; *f; f += wcslen(f) + 1) v.push_back(dir + L"\\" + f);
    if (v.empty()) v.push_back(dir);
    return v;
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_LOG: append_logs(); return 0;
    case WM_APP_SET: apply_setting((int)wp, (int)lp); return 0;
    case WM_APP_CLIP: clip_set(*(const string*)lp); return 0;
    case WM_CLIPBOARDUPDATE: clip_changed(); return 0;
    case WM_APP_WALL: {
        std::unique_ptr<string> cert((string*)lp);
        Wall& w = g_walls[cert ? *cert : ""];
        w = {};
        if (!cert) w.src = pic_decode(wall_jpeg());
        RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return 0;
    }
    case WM_CONTEXTMENU: pc_menu(GetDlgCtrlID((HWND)wp) - ID_PCGO, {(short)LOWORD(lp), (short)HIWORD(lp)}); return 0;
    case WM_TIMER: refresh_status(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(h); return 0;
    case WM_DRAWITEM: draw_item((DRAWITEMSTRUCT*)lp); return TRUE;
    case WM_CTLCOLORSTATIC:  // chữ tĩnh và ô nhật ký
        if (LRESULT r = ctl_color(wp, lp)) return r;
        break;
    case WM_COMMAND:
        if (HIWORD(wp) != BN_CLICKED) return 0;  // bấm đúp vào một máy thì chỉ vào một lần
        if (LOWORD(wp) == IDOK) {
            press_focused();
        } else if (LOWORD(wp) == ID_ACCOUNT) {
            account_dialog();
        } else if (LOWORD(wp) == ID_PAIR) {
            pair_dialog();
        } else if (LOWORD(wp) == ID_DDNS) {
            ddns_dialog();
        } else if (LOWORD(wp) == ID_SEND) {
            auto f = pick_files();
            if (!f.empty()) go(offer_files, f);
        } else if (LOWORD(wp) == ID_RECVDIR) {
            ShellExecuteW(h, L"open", recv_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (LOWORD(wp) == ID_VNC) {
            vnc_dialog();
        } else if (LOWORD(wp) == ID_UPDATE) {  // bản zip/tự build: mở trang tải; bản đã cài: cập nhật ngay
            if (latest_update().tag.empty()) go(check_now);
            else if (installed_copy()) go(update_now, latest_update(), false);
            else ShellExecuteW(h, L"open", RELEASES, nullptr, nullptr, SW_SHOWNORMAL);
        } else if (LOWORD(wp) == ID_FORGET) {
            if (MessageBoxW(h, L"Mọi iPhone, TV, trình duyệt đã ghép sẽ phải đăng nhập lại bằng mật khẩu, và phiên đang phát bị ngắt.",
                            L"Đăng xuất mọi thiết bị?", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return 0;
            forget_devices();
            {
                std::lock_guard g(g_cmu);
                if (g_current) g_current->kick(4001, "PC đã đăng xuất mọi thiết bị");
            }
            logf("Đã đăng xuất mọi thiết bị: lần sau phải nhập mật khẩu");
        } else if (LOWORD(wp) == ID_KICK) {
            std::lock_guard g(g_cmu);
            if (g_current) g_current->kick(4001, "PC đã ngắt kết nối");
        } else if (LOWORD(wp) == ID_PCADD) {
            pc_connect({});
        } else if (LOWORD(wp) >= ID_PCGO && LOWORD(wp) < ID_PCGO + (int)g_pcrows.size()) {
            pc_connect(g_pcrows[LOWORD(wp) - ID_PCGO].pc);
        } else if (LOWORD(wp) >= ID_PCDEL && LOWORD(wp) < ID_PCDEL + (int)g_pcrows.size()) {
            if (pc_saved(LOWORD(wp) - ID_PCDEL)) pc_forget(Pc(g_pcrows[LOWORD(wp) - ID_PCDEL].pc));
        } else if (LOWORD(wp) >= ID_NAV && LOWORD(wp) < ID_NAV + PG_COUNT) {
            show_page(LOWORD(wp) - ID_NAV);
        } else if (LOWORD(wp) >= ID_SEG && LOWORD(wp) < ID_NAV) {
            int grp = (LOWORD(wp) - ID_SEG) / 10, idx = (LOWORD(wp) - ID_SEG) % 10;
            apply_setting(grp, grp == 0 ? RES_W[idx] : grp == 1 ? FPS_V[idx] : grp == 2 ? RATE_V[idx] : idx);
        }
        return 0;
    case WM_DROPFILES: {  // kéo file vào cửa sổ: gửi tới iPhone
        go(offer_files, dropped((HDROP)wp));
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const wchar_t*)lp, L"ImmersiveColorSet")) apply_theme();  // người dùng đổi sáng/tối
        if (wp == SPI_SETDESKWALLPAPER) wall_load();
        break;
    case WM_DPICHANGED: {
        RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        if (g_view) view_layout(*g_view);
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }
    case WM_DESTROY: {
        {  // tắt app lúc TV đang khớp độ phân giải: trả lại độ phân giải cũ trước khi ExitProcess
            std::lock_guard g(g_cmu);
            if (g_current) g_current->restore_mode();
        }
        if (g_reg.pServiceInstance) DnsServiceDeRegister(&g_reg, nullptr);
        Igd u;  // app tắt thì đóng cổng router, không để cổng mở khi không có gì nghe
        {
            std::lock_guard g(g_igdmu);
            u = g_igd;
        }
        igd_unmap(u);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void run_ui() {
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wnd_proc, wc.hInstance = hi, wc.lpszClassName = L"RemoteDeskHost";
    wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1)), wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    RegisterClassExW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    // WS_EX_COMPOSITED: vẽ xong cả cửa sổ rồi mới đưa lên màn, không thì mỗi lần đổi trang bản tối nháy ô trắng
    g_hwnd = CreateWindowExW(WS_EX_COMPOSITED, wc.lpszClassName, L"Remote Desk", style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100,
                             nullptr, nullptr, hi, nullptr);
    RECT rc{0, 0, S(WIN_W), S(WIN_H)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, GetDpiForWindow(g_hwnd));
    SetWindowPos(g_hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    // Hàng tên trang ở trên cùng; cập nhật ở mép phải
    for (int i = 0; i < PG_COUNT; i++) ctl(L"BUTTON", NAV[i], WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 44, ID_NAV + i, F_NAV, R_INK, R_CANVAS);
    h_upd = ctl(L"BUTTON", L"", WS_TABSTOP | BS_OWNERDRAW, X1 - 220, 5, 220, 32, ID_UPDATE, F_BODY, R_SLATE, R_CANVAS);

    // Máy tính: PC này là màn hình lớn (paint), bên phải là các PC khác
    g_mkpage = PG_HOME;
    label((wide(pc_name()) + L", máy này").c_str(), X0, 360, SCR_W, 28, F_HEAD, R_INK, R_CANVAS, SS_LEFT | SS_ENDELLIPSIS);
    h_state = label(L"", X0, 391, SCR_W, 20, F_BODY, R_SLATE);
    h_new = button(L"Tạo tài khoản", X0, 429, 130, ID_ACCOUNT, R_BLUE);
    h_pair = button(L"Ghép iPhone bằng mã QR", X0, 429, 196, ID_PAIR);
    h_kick = button(L"Ngắt kết nối", X0, 429, 124, ID_KICK);
    label(L"Máy khác", GRID_X, Y0, X1 - GRID_X, 22, F_SECTION, R_INK);
    for (int i = 0; i < PC_SHOW; i++) h_pcs[i] = ctl(L"BUTTON", L"", WS_TABSTOP | BS_OWNERDRAW, GRID_X, Y0 + 33, 163, 158, ID_PCGO + i, F_BODY, R_INK, R_CANVAS);
    h_pcadd = ctl(L"BUTTON", L"Thêm máy bằng địa chỉ", WS_TABSTOP | BS_OWNERDRAW, GRID_X, Y0 + 33, 163, 158, ID_PCADD, F_BODY, R_INK, R_CANVAS);
    h_nopc = label(L"Mở Remote Desk trên PC khác cùng mạng thì PC đó tự hiện ở đây. Ở mạng khác thì thêm bằng địa chỉ.", GRID_X, Y0 + 194, X1 - GRID_X, 40, F_BODY, R_SLATE);

    // Thiết bị: ai vào được máy này, và vào từ đâu
    g_mkpage = PG_DEVICES;
    g_rules.push_back({PG_DEVICES, Y0, 3 * 54, 3, false});
    row(Y0, L"", L"iPhone, TV, trình duyệt và PC khác đăng nhập vào máy này bằng tài khoản này.", &h_acct);
    h_accbtn = button(L"", X1 - BTN_W, Y0 + 10, BTN_W, ID_ACCOUNT);
    h_devs = row(Y0 + 54, L"Thiết bị đã đăng nhập", L"");
    h_forget = button(L"Đăng xuất hết", X1 - BTN_W, Y0 + 64, BTN_W, ID_FORGET);
    row(Y0 + 108, L"iPhone mới", L"Quét mã là vào thẳng, không phải gõ địa chỉ hay mật khẩu.");
    button(L"Ghép bằng mã QR", X1 - BTN_W, Y0 + 118, BTN_W, ID_PAIR);
    label(L"Vào từ ngoài nhà", X0, Y0 + 186, 400, 22, F_SECTION, R_INK);
    constexpr int Y1 = Y0 + 214;
    g_rules.push_back({PG_DEVICES, Y1, 2 * 54, 2, false});
    row(Y1, L"Từ Internet", L"Mở cổng trên router để thiết bị dùng 4G hay Wi‑Fi nơi khác vào thẳng máy này.");
    segmented(4, {L"Tắt", L"Bật"}, X1 - BTN_W, Y1 + 11, BTN_W);
    h_ddns = row(Y1 + 54, L"Tên miền riêng", L"");
    button(L"Đặt tên miền", X1 - BTN_W, Y1 + 64, BTN_W, ID_DDNS);
    h_net = label(L"", X0, Y1 + 122, X1 - X0, 40, F_SMALL, R_SLATE);

    g_mkpage = PG_PICTURE;
    g_rules.push_back({PG_PICTURE, Y0, 5 * 54, 5, false});
    const struct { int grp; const wchar_t* name; std::vector<std::wstring> items; } rows[] = {
        {0, L"Độ phân giải", {L"720p", L"1080p", L"1440p", L"Gốc"}}, {1, L"Khung hình mỗi giây", {L"30", L"60", L"90", L"120"}},
        {2, L"Bitrate, Mbps", {L"5", L"10", L"20", L"30", L"50"}},     {3, L"Mã hoá", {L"H.264", L"HEVC"}},
        {5, L"Màn hình phát", {L"Chính", L"Thứ 2", L"Thứ 3"}}};
    for (int i = 0; i < 5; i++) {
        int y = Y0 + i * 54;
        g_segname[rows[i].grp] = rows[i].name;
        g_segtitle[rows[i].grp] = label(rows[i].name, X0, y + 18, 400, 20, F_BODY, R_INK);
        segmented(rows[i].grp, rows[i].items, X1 - 360, y + 11, 360);
    }
    label(L"Đổi là thiết bị thấy ngay, không phải kết nối lại. Hình giật thì hạ bitrate hoặc độ phân giải.", X0, Y0 + 284, X1 - X0, 20, F_SMALL, R_SLATE);
    label(L"Muốn TV làm màn hình phụ: cài driver màn hình ảo có chữ ký (Virtual Display Driver) để Windows có thêm màn hình, rồi chọn Thứ 2 ở đây hoặc trên TV.",
          X0, Y0 + 306, X1 - X0, 40, F_SMALL, R_SLATE);

    // Chuyển file: kéo file vào cửa sổ (trang nào cũng được) hoặc chọn file
    g_mkpage = PG_FILES;
    g_rules.push_back({PG_FILES, Y0, 226, 1, true});
    label(L"Kéo file vào cửa sổ này để gửi sang máy đang điều khiển", X0 + 4, Y0 + 100, X1 - X0 - 8, 20, F_BODY, R_INK, R_CANVAS, SS_CENTER);
    h_send = button(L"Chọn file…", (X0 + X1) / 2 - 62, Y0 + 134, 124, ID_SEND, R_BLUE);
    h_sendhint = label(L"", X0 + 4, Y0 + 180, X1 - X0 - 8, 18, F_SMALL, R_SLATE, R_CANVAS, SS_CENTER | SS_ENDELLIPSIS);
    row(Y0 + 244, L"File nhận được", L"Lưu trong Tải về\\Remote Desk.");
    button(L"Mở thư mục", X1 - BTN_W, Y0 + 254, BTN_W, ID_RECVDIR);

    // Khác: iPhone đã jailbreak có TrollVNC (tự tìm qua Bonjour), nhật ký, phiên bản
    g_mkpage = PG_MORE;
    label(L"Điều khiển iPhone đã jailbreak", X0, Y0, 500, 22, F_SECTION, R_INK);
    h_vnc = row(Y0 + 26, L"", L"", &h_vncname);
    button(L"Điều khiển", X1 - BTN_W, Y0 + 36, BTN_W, ID_VNC);
    label(L"Trong cửa sổ iPhone, chuột trái là chạm, giữ và kéo để vuốt; chuột phải là nút Home, chuột giữa là nút nguồn; cuộn để vuốt lên xuống; Ctrl thay cho Command.",
          X0, Y0 + 82, X1 - X0, 38, F_SMALL, R_SLATE);
    label(L"Nhật ký", X0, Y0 + 138, 400, 22, F_SECTION, R_INK);
    label((newer(RD_VERSION, "0") ? L"Phiên bản " + wide(RD_VERSION) : std::wstring(L"Bản tự build")).c_str(), X1 - 300, Y0 + 141, 300, 18, F_SMALL, R_SLATE, R_CANVAS, SS_RIGHT);
    h_log = ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, X0, Y0 + 168, X1 - X0, WIN_H - Y0 - 168 - 20, 0, F_SMALL, R_SLATE, R_CANVAS);
    g_mkpage = -1;
    sync_sel();
    apply_vis();

    layout();
    apply_theme();
    append_logs();
    refresh_status();
    refresh_pcs();
    wall_load();
    SetTimer(g_hwnd, 1, 1000, nullptr);
    DragAcceptFiles(g_hwnd, TRUE);
    if (!g_test) AddClipboardFormatListener(g_hwnd);
    go(pc_probe_loop);
    if (g_test) SetWindowPos(g_hwnd, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000, 100, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(g_hwnd, g_min ? SW_SHOWMINNOACTIVE : g_test ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!has_account()) account_dialog();  // lần đầu chạy: tạo tài khoản ngay
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0)
        if (!(g_panel && IsDialogMessageW(g_panel, &m)) && !IsDialogMessageW(g_hwnd, &m)) TranslateMessage(&m), DispatchMessageW(&m);
}

// ======================= Self-test =======================
#define CHECK(x) do { if (!(x)) { printf("SELF-TEST LỖI dòng %d: %s\n", __LINE__, #x); return 1; } } while (0)
static int self_test() {
    // WebSocket accept (ví dụ trong RFC 6455)
    CHECK(ws_accept("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    CHECK(ws_frame(2, string(300, 'x')).substr(0, 4) == string("\x82\x7e\x01\x2c", 4));
    // JSON
    string s;
    double d;
    CHECK(jstr(R"({"t":"text","s":"a\"t\":\u1ec7\ud83d\ude00\\"})", "s", s) && s == "a\"t\":\xe1\xbb\x87\xf0\x9f\x98\x80\\");
    CHECK(jstr(R"({"s":"\"t\":\"x","t":"k"})", "t", s) && s == "k");
    CHECK(!jstr(R"({"user":"\uzzzz"})", "user", s) && !jstr(R"({"user":"\u12"})", "user", s));  // tin chưa xác thực không làm sập app
    CHECK(jnum(R"({"t":"m","x":0.25})", "x", d) && d == 0.25 && !jnum(R"({"x":"a"})", "x", d));
    CHECK(jstr("{\"s\":\"" + jesc("a\"b\\\n\té\r\x01") + "\"}", "s", s) && s == "a\"b\\\n\té\r");
    {  // hình nền: cắt giữa cho vừa khung, máy tắt thì xám và tối, nửa dưới tối dần khi có chữ đè lên
        CHECK(name_hue("PC-THU") == 223 && name_hue("PC văn phòng") == 138);  // cùng số với app TV và iPhone
        Gdiplus::Bitmap wide_pic(2560, 640);
        {
            Gdiplus::Graphics g(&wide_pic);
            Gdiplus::SolidBrush red(Gdiplus::Color(255, 200, 0, 0)), blue(Gdiplus::Color(255, 0, 0, 200));
            g.FillRectangle(&red, 0, 0, 1280, 640), g.FillRectangle(&blue, 1280, 0, 1280, 640);
        }
        Pic p = pic_decode(pic_jpeg(wide_pic));
        CHECK(p && p->GetWidth() == 1280 && p->GetHeight() == 320 && !pic_decode("không phải ảnh") && !pic_decode(""));
        auto at = [](const Pic& i, int x, int y) { Gdiplus::Color c; i->GetPixel(x, y, &c); return c; };
        Pic fit = pic_fit(*p, 100, 100), off = pic_fit(*p, 100, 100, true), shade = pic_fit(*p, 100, 100, false, true);
        Gdiplus::Color l = at(fit, 20, 50), r = at(fit, 80, 50), d = at(off, 20, 50);
        CHECK(l.GetR() > 180 && l.GetB() < 20 && r.GetB() > 180 && r.GetR() < 20 && l.GetA() == 255 && at(fit, 0, 0).GetA() == 255);
        CHECK(abs(d.GetR() - d.GetB()) < 3 && d.GetR() < 40 && at(shade, 20, 20).GetR() > 180 && at(shade, 20, 98).GetR() < 60);
    }
    {  // chép dán: clipboard thật, nhưng trong một window station riêng nên không đụng clipboard của người đang dùng máy
        bool ok = false, made = false;
        HWINSTA old = GetProcessWindowStation(), ws = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
        if (ws && SetProcessWindowStation(ws)) {
            HDESK dk = CreateDesktopW(L"rdtest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
            std::thread([&] {
                if (!dk || !SetThreadDesktop(dk)) return;
                made = true;
                g_hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
                clip_set("một\nhai\r\nba");
                ok = clip_get() == "một\r\nhai\r\nba" && g_clip_last == "một\r\nhai\r\nba";
                if (clip_open()) {  // mục của trình quản lý mật khẩu: không được đọc
                    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 4);
                    SetClipboardData(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), h);
                    CloseClipboard();
                }
                ok &= clip_get().empty();
                DestroyWindow(g_hwnd);
                g_hwnd = nullptr;
            }).join();
            SetProcessWindowStation(old);
            if (dk) CloseDesktop(dk);
        }
        if (ws) CloseWindowStation(ws);
        g_clip_last.clear();
        if (!made) printf("chép dán: không tạo được window station riêng, bỏ qua\n");
        else CHECK(ok);
    }
    // Điều khiển: chỉ dựng INPUT, không gửi
    std::vector<INPUT> in;
    CHECK(combo("ctrl+shift+esc", true, in) && in.size() == 3 && in[0].ki.wVk == 17 && in[2].ki.wVk == 27 && !(in[0].ki.dwFlags & KEYEVENTF_KEYUP));
    in.clear();
    CHECK(combo("CTRL+SHIFT+ESC", false, in) && in[0].ki.wVk == 27 && in[2].ki.wVk == 17 && (in[0].ki.dwFlags & KEYEVENTF_KEYUP));
    in.clear();
    CHECK(combo("UP", true, in) && (in[0].ki.dwFlags & KEYEVENTF_EXTENDEDKEY) && !combo("FOO", true, in));
    in.clear();
    CHECK(combo("F5", true, in) && in[0].ki.wVk == VK_F5 && combo("f24", true, in) && in[1].ki.wVk == VK_F24 && !combo("F25", true, in) &&
          !combo("F0", true, in));
    in.clear();
    CHECK(combo("W", true, in) && (in[0].ki.dwFlags & KEYEVENTF_SCANCODE) && in[0].ki.wScan == 0x11);  // scan code cho game
    in.clear();
    CHECK(translate(R"({"t":"m","x":1,"y":0.5})", in) && in[0].mi.dx == 65535 && in[0].mi.dy == 32768);
    in.clear();
    CHECK(translate(R"({"t":"text","s":"a\ud83d\ude00"})", in) && in.size() == 6 && in[2].ki.wScan == 0xD83D && in[4].ki.wScan == 0xDE00);
    in.clear();
    {  // tay cầm, thư viện game, chuột trên màn hình phụ
        vigem::Report r;
        CHECK(pad_report(R"({"t":"pad","b":4097,"lt":300,"rt":7,"lx":-40000,"ly":123,"rx":0,"ry":32767})", r) && r.buttons == 0x1001 &&
              r.lt == 255 && r.rt == 7 && r.lx == -32768 && r.ly == 123 && r.ry == 32767 && !pad_report(R"({"t":"pad"})", r));
        auto v = vdf_all("\"libraryfolders\"\n{\n\"0\" {\n\t\t\"path\"\t\t\"C:\\\\Steam\"\n}\n\"1\" { \"path\" \"D:\\\\Lib\" }", "path");
        CHECK(v.size() == 2 && v[0] == "C:\\Steam" && v[1] == "D:\\Lib");
        CHECK(games_json({{"steam:1", "A \"B\"", L"x", L"u"}}) == R"({"t":"games","list":[{"id":"steam:1","name":"A \"B\"","art":true}]})");
        std::vector<INPUT> mi;
        RECT sec{-1920, 0, 0, 1200};
        CHECK(translate(R"({"t":"m","x":0,"y":0})", mi, &sec) && (mi[0].mi.dwFlags & MOUSEEVENTF_VIRTUALDESK));
        RECT prim{0, 0, 1920, 1080};
        mi.clear();
        CHECK(translate(R"({"t":"m","x":1,"y":1})", mi, &prim) && mi[0].mi.dx == 65535 && !(mi[0].mi.dwFlags & MOUSEEVENTF_VIRTUALDESK));
        printf("games: %zu\n", list_games().size());
    }
    CHECK(translate(R"({"t":"w","dy":-40})", in) && (LONG)in[0].mi.mouseData == -40 && !translate(R"({"t":"zz"})", in));
    // HEVC: nhận diện NAL, gắn lại VPS/SPS/PPS vào khung khoá
    string hh, h1 = string("\0\0\0\1\x40\x01\x0c", 7) + string("\0\0\0\1\x42\x01\x01", 7) + string("\0\0\0\1\x44\x01\xc0", 7) +
                    string("\0\0\0\1\x26\x01\xaf", 7);
    string h2 = string("\0\0\0\1\x26\x01\x9a", 7), h3 = string("\0\0\0\1\x02\x01\xd0", 7);
    CHECK(fix_headers(h1, hh, true) && hh.size() == 21 && fix_headers(h2, hh, true) && has_nal(h2, 32, true) && has_nal(h2, 34, true));
    CHECK(!fix_headers(h3, hh, true) && !has_nal(h3, 32, true) && !is_key(h1, false));
    // Tài khoản: PBKDF2 đúng chuẩn (vector thử đã biết), tạo/đọc lại/kiểm mật khẩu, chặn dò từ Internet
    CHECK(pbkdf2_hex("password", "salt", 1) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        g_accfile = std::wstring(tmp) + L"rd_selftest_account.txt";
        DeleteFileW(g_accfile.c_str());
        load_account();
        CHECK(!has_account() && !check_login("", ""));
        CHECK(!set_account("  ", "matkhau123").empty() && !set_account("vdt", "ngan").empty() && !has_account());
        CHECK(set_account(" VDT ", "mật khẩu dài").empty() && account_user() == "VDT");
        load_account();  // đọc lại từ file
        CHECK(check_login("vdt", "mật khẩu dài") && check_login(" Vdt", "mật khẩu dài"));
        CHECK(!check_login("vdt", "mật khẩu dàI") && !check_login("khac", "mật khẩu dài") && !check_login("vdt", ""));
        DeleteFileW(g_accfile.c_str());
    }
    for (int i = 0; i < 19; i++) net_login_failed();
    CHECK(!net_login_blocked());
    net_login_failed();
    CHECK(net_login_blocked());
    {
        std::lock_guard g(g_failmu);
        g_netblock = {};
    }
    // Khoá thiết bị, chống dò, nhận diện địa chỉ riêng, đọc trả lời của router (không đụng router thật)
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        g_devfile = std::wstring(tmp) + L"rd_selftest_devices.txt";
        string tk = issue_token();
        load_devices();  // đọc lại từ file
        CHECK(tk.size() == 64 && token_ok(tk) && !token_ok(string(64, '0')) && !token_ok("abc"));
        // mã QR: dùng một lần, sai thì không mất mã, đóng hộp là hết hiệu lực
        string pc = pair_start();
        CHECK(pc.size() == 32 && pair_active() && !pair_ok("") && !pair_ok(string(32, '0')) && pair_ok(pc) && !pair_ok(pc) && !pair_active());
        pc = pair_start();
        pair_stop();
        CHECK(!pair_ok(pc));
        forget_devices();
        CHECK(!token_ok(tk) && device_count() == 0);
        DeleteFileW(g_devfile.c_str());
    }
    // Cập nhật: so phiên bản, đọc JSON Release (dạng có khoảng trắng như api.github.com trả về), lấy đúng asset bộ cài
    CHECK(newer("v1.10.0", "1.9.2") && newer("1.2", "1.1.9") && !newer("1.2.0", "1.2") && !newer("1.1.1", "v1.2.0") && !newer("1.0", "dev") &&
          !newer("dev", "0") && newer("1.2.0", "0"));
    {
        string js = R"({"tag_name": "v1.2.0", "assets": [
          {"name": "RemoteDesk-iOS-v1.2.0-unsigned.ipa", "digest": "sha256:aa", "browser_download_url": "https://github.com/a/b/x.ipa"},
          {"name": "RemoteDesk-Windows-v1.2.0-Setup.exe", "uploader": {"login": "x"}, "digest": "sha256:bb",
           "browser_download_url": "https://github.com/a/b/releases/download/v1.2.0/RemoteDesk-Windows-v1.2.0-Setup.exe"}]})";
        Release r;
        CHECK(parse_release(js, r) && r.tag == "v1.2.0" && r.sha == "bb" && r.url.ends_with("v1.2.0-Setup.exe"));
        string nodig = R"({"tag_name":"v2","assets":[{"digest":"sha256:aa","browser_download_url":"https://github.com/x.ipa"},
                          {"browser_download_url":"https://github.com/y-Setup.exe"}]})";
        CHECK(parse_release(nodig, r) && r.sha.empty() && !parse_release(R"({"tag_name":"v3","assets":[]})", r) &&
              !parse_release(R"({"tag_name":"v3","assets":[{"browser_download_url":"http://evil/x-Setup.exe"}]})", r));
    }
    // Chuyển file: tên an toàn, đọc query/header
    CHECK(safe_name("../../Windows/a.txt") == "a.txt" && safe_name("C:\\x\\b:c?.jpg") == "b_c_.jpg" && safe_name("con.txt") == "_con.txt" &&
          safe_name(" ..") == "file" && safe_name("ảnh đẹp.heic") == "ảnh đẹp.heic" && safe_name(string(300, 'a') + ".mp4").size() == 180 &&
          safe_name(string(300, 'a') + ".mp4").ends_with(".mp4"));
    CHECK(url_dec("%E1%BA%A3nh+1%2Fx.jpg") == "ảnh 1/x.jpg" && qparam("a=1&name=x%20y&id=z", "name") == "x%20y" && qparam("a=1", "id").empty());
    {
        string rq = "POST /upload HTTP/1.1\r\nX-Token:  abc \r\nContent-Length: 12\r\n", lw = rq;
        std::transform(lw.begin(), lw.end(), lw.begin(), ::tolower);
        CHECK(header(rq, lw, "x-token") == "abc" && header(rq, lw, "content-length") == "12" && header(rq, lw, "range").empty());
    }
    CHECK(human(512) == "512 B" && human(1536) == "1.5 KB" && human(3u << 20) == "3.0 MB");
    // Mã QR: khớp đúng từng ô với thư viện qrcode của Python (phiên bản 1, mask 2); link ghép mã hoá đúng
    {
        static const uint32_t want[21] = {0x1FC07F, 0x104341, 0x17545D, 0x17575D, 0x175B5D, 0x105141, 0x1FD57F,
                                          0x001F00, 0x17CD7C, 0x0901BD, 0x1BFE8E, 0x1A28AD, 0x0DCEC0, 0x00172A,
                                          0x1FC5CE, 0x10538D, 0x175941, 0x175578, 0x175AC8, 0x10482C, 0x1FDE0A};
        Qr q = qr_make("RemoteDesk", 2);
        bool same = q.size == 21;
        for (int y = 0; same && y < 21; y++)
            for (int x = 0; x < 21; x++) same &= q.at(x, y) == (bool)((want[y] >> (20 - x)) & 1);
        CHECK(same);
        CHECK(qr_make(string(200, 'a')).size == 57 && qr_make(string(2332, 'a')).size == 0);
        CHECK(url_enc("DESKTOP-1 é&=") == "DESKTOP-1%20%C3%A9%26%3D" && url_enc("1.2.3.4:9,5.6.7.8") == "1.2.3.4:9,5.6.7.8");
        CHECK(ddns_norm(" Nha ") == "nha.duckdns.org" && ddns_norm("pc.example.vn") == "pc.example.vn" && ddns_norm("a b").empty() &&
              ddns_norm("a..b").empty() && ddns_norm(".x").empty() && ddns_norm("nhà").empty() && ddns_norm("").empty());
    }
    CHECK(is_private("192.168.0.103") && is_private("100.99.1.1") && is_private("172.20.10.2") && is_private("127.0.0.1"));
    CHECK(!is_private("203.0.113.7") && !is_private("172.32.0.1") && !is_private("100.128.0.1"));
    for (int i = 0; i < 4; i++) auth_failed("203.0.113.9");
    CHECK(!auth_locked("203.0.113.9"));
    auth_failed("203.0.113.9");
    CHECK(auth_locked("203.0.113.9") && !auth_locked("203.0.113.10"));
    auth_ok("203.0.113.9");
    CHECK(!auth_locked("203.0.113.9"));
    {
        string h, pa;
        int pt;
        CHECK(split_url("http://192.168.0.1:1900/gatedesc.xml", h, pt, pa) && h == "192.168.0.1" && pt == 1900 && pa == "/gatedesc.xml");
        CHECK(split_url("http://10.0.0.1/ctl", h, pt, pa) && pt == 80 && pa == "/ctl" && !split_url("https://x/", h, pt, pa));
        CHECK(xml_tag("<a><NewExternalIPAddress>1.2.3.4</NewExternalIPAddress></a>", "NewExternalIPAddress") == "1.2.3.4");
    }
    // Bitrate thích ứng và địa chỉ Tailscale
    int calm = 0;
    CHECK(adapt_bitrate(20, 20, 0.8, calm) == 14 && adapt_bitrate(2, 20, 0.9, calm) == 2);
    CHECK(adapt_bitrate(14, 20, 0.05, calm) == 14 && adapt_bitrate(14, 20, 0.05, calm) == 16);
    CHECK(adapt_bitrate(20, 20, 0.05, calm) == 20 && adapt_bitrate(14, 20, 0.3, calm) == 14 && calm == 0);
    {  // thu nhỏ nội suy: sọc đen trắng 1 px thu còn nửa thì ra xám (lấy mẫu gần nhất ra toàn đen hoặc trắng)
        std::vector<uint8_t> src(8 * 4 * 4), nv(4 * 2 * 3 / 2);
        for (int i = 0; i < 32; i++) for (int c = 0; c < 3; c++) src[i * 4 + c] = (i % 2) ? 255 : 0;
        bgra_to_nv12(src.data(), 8, 4, nv.data(), 4, 2);
        CHECK(nv[0] > 100 && nv[0] < 160 && nv[5] > 100 && nv[5] < 160);
        bgra_to_nv12(src.data(), 8, 4, std::vector<uint8_t>(8 * 4 * 3 / 2).data(), 8, 4);  // cùng cỡ: không đọc lố
        int dw, dh;
        fit_size(1920, 1200, 1920, 1920, 1080, dw, dh);
        CHECK(dw == 1728 && dh == 1080);
        fit_size(2560, 1440, 0, 0, 0, dw, dh);
        CHECK(dw == 2560 && dh == 1440);
        fit_size(1920, 1080, 1280, 3840, 2160, dw, dh);
        CHECK(dw == 1280 && dh == 720);
        fit_size(5120, 1440, 0, 0, 0, dw, dh, 4096);
        CHECK(dw == 4096 && dh == 1152);
        fit_size(5120, 1440, 0, 5120, 2160, dw, dh, 4096);
        CHECK(dw == 4096 && dh == 1152);
        std::vector<Mode> ms{{1920, 1200, 144}, {1920, 1080, 60}, {1920, 1080, 144}, {1280, 720, 60}, {2560, 1440, 60}};
        CHECK(pick_mode(ms, 144, 1920, 1080) == 2);
        CHECK(pick_mode(ms, 144, 3840, 2160) == 4);  // TV 4K, PC không có 4K: lớn nhất cùng tỉ lệ
        CHECK(pick_mode(ms, 60, 1280, 1024) == -1);
    }
    {  // màn hình đặt dọc: xoay 90 (thuận chiều kim đồng hồ), 180, 270 độ; ảnh lớn hơn một khối 32 điểm
        const uint32_t src[6] = {1, 2, 3, 4, 5, 6}, want[3][6] = {{4, 1, 5, 2, 6, 3}, {6, 5, 4, 3, 2, 1}, {3, 6, 2, 5, 1, 4}};
        for (int r = 1; r <= 3; r++) {
            uint32_t got[6];
            rotate_bgra((const uint8_t*)src, 12, 3, 2, r, (uint8_t*)got);
            CHECK(!memcmp(got, want[r - 1], sizeof got));
        }
        std::vector<uint32_t> a(70 * 45), b(a), c(a);
        for (size_t i = 0; i < a.size(); i++) a[i] = (uint32_t)i;
        rotate_bgra((uint8_t*)a.data(), 70 * 4, 70, 45, 1, (uint8_t*)b.data());
        rotate_bgra((uint8_t*)b.data(), 45 * 4, 45, 70, 3, (uint8_t*)c.data());
        CHECK(a == c);
    }
    CHECK(virtual_name(L"vEthernet (WSL) Hyper-V Virtual Ethernet Adapter") && !virtual_name(L"Ethernet Intel(R) Ethernet Controller"));
    CHECK(is_tailscale("100.100.1.2") && !is_tailscale("100.20.1.1") && !is_tailscale("192.168.0.103"));
    // Màu: trắng -> Y 235, đen -> Y 16, xám -> U/V 128
    std::vector<uint8_t> px = {255, 255, 255, 0, 0, 0, 0, 0, 128, 128, 128, 0, 128, 128, 128, 0}, nv(6);
    bgra_to_nv12(px.data(), 2, 2, nv.data(), 2, 2);
    CHECK(nv[0] == 235 && nv[1] == 16 && nv[4] == 128 && nv[5] == 128);
    {  // chia nhiều nhân phải ra đúng như một nhân (so với cách tính từng điểm)
        int W = 640, H = 362;
        std::vector<uint8_t> src((size_t)W * H * 4), a((size_t)W * H * 3 / 2);
        for (size_t i = 0; i < src.size(); i++) src[i] = (uint8_t)(i * 31 + i / 7);
        bgra_to_nv12(src.data(), W, H, a.data(), W, H);
        bool same = true;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const uint8_t* q = &src[((size_t)y * W + x) * 4];
                same &= a[(size_t)y * W + x] == (uint8_t)(((47 * q[2] + 157 * q[1] + 16 * q[0] + 128) >> 8) + 16);
                if (!(y & 1) && !(x & 1))
                    same &= a[(size_t)W * H + (size_t)(y / 2) * W + x] == (uint8_t)(((-26 * q[2] - 86 * q[1] + 112 * q[0] + 128) >> 8) + 128);
            }
        CHECK(same);
    }
    // SPS/PPS gắn lại vào IDR
    string hdr, k1 = string("\0\0\0\1\x67\x42\0\0\1\x68\xce\0\0\1\x65\x88", 16), k2 = string("\0\0\0\1\x65\x99", 6);
    CHECK(fix_headers(k1, hdr) && hdr.size() == 12 && fix_headers(k2, hdr) && has_nal(k2, 7) && has_nal(k2, 8));
    // Encoder: phần cứng và phần mềm, khung đầu có SPS+IDR, ép khung khoá được
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int ok_enc = 0;
    for (int only : {1, 2}) {
        Encoder e;
        if (!e.init(640, 360, 30, 4, only)) { printf("encoder %s: không có\n", only == 1 ? "phần cứng" : "phần mềm"); continue; }
        std::vector<uint8_t> f(640 * 360 * 3 / 2);
        std::vector<string> o;
        std::vector<bool> keys;
        for (int i = 1; i <= 8; i++) {
            for (size_t j = 0; j < f.size(); j++) f[j] = (uint8_t)(j * 7 + i * 13);
            CHECK(e.encode(f.data(), i, i == 1 || i == 5, o));  // init đã dùng IDR đầu cho khung thử
        }
        e.drain(o, 500);
        CHECK(e.pending == 0 && o.size() == 8);  // đủ một gói cho mỗi khung, không mất khung nào
        for (auto& x : o) keys.push_back(has_nal(x, 5));
        CHECK(!o.empty() && has_nal(o[0], 7) && has_nal(o[0], 5));
        CHECK(std::count(keys.begin(), keys.end(), true) >= 1 && std::count(keys.begin(), keys.end(), false) >= 1);
        printf("encoder %s: %s, %zu gói, khoá ở %s\n", only == 1 ? "phần cứng" : "phần mềm", e.name.c_str(), o.size(),
               std::count(keys.begin() + 1, keys.end(), true) ? "khung ép" : "khung đầu");
        ok_enc++;
    }
    CHECK(ok_enc > 0);
    {
        Encoder e;  // HEVC phần cứng: gói đầu phải có VPS + SPS + PPS + khung khoá
        if (e.init(640, 360, 30, 4, 1, true)) {
            std::vector<uint8_t> f(640 * 360 * 3 / 2, 100);
            std::vector<string> o;
            for (int i = 1; i <= 4; i++) CHECK(e.encode(f.data(), i, i == 1, o));
            e.drain(o, 500);
            CHECK(!o.empty() && has_nal(o[0], 32, true) && has_nal(o[0], 33, true) && has_nal(o[0], 34, true) && is_key(o[0], true));
            printf("encoder HEVC: %s, %zu gói\n", e.name.c_str(), o.size());
        } else {
            printf("encoder HEVC: không có (sẽ dùng H.264)\n");
        }
    }
    // TrollVNC: độ dài compact, xác thực VNC (vector tính bằng thư viện cryptography của Python), phím, và giải mã
    // Tight: một màu, zlib dùng tiếp qua nhiều ô và sau khi reset luồng, bảng màu 1 bit, gradient, JPEG
    {
        auto reader = [](const std::vector<uint8_t>& d, size_t& pos) -> ReadFn {
            return [&d, &pos](void* p, size_t n) {
                if (pos + n > d.size()) return false;
                memcpy(p, d.data() + pos, n), pos += n;
                return true;
            };
        };
        size_t pos = 0;
        uint32_t n = 0;
        std::vector<uint8_t> msg = {0x90, 0x4E, 0x05};
        CHECK(tight_len(reader(msg, pos), n) && n == 10000 && pos == 2);
        msg = {0xFF, 0xFF, 0x01}, pos = 0;
        CHECK(tight_len(reader(msg, pos), n) && n == 0x7FFF && pos == 3);
        uint8_t ch[16], out[16];
        for (int i = 0; i < 16; i++) ch[i] = (uint8_t)i;
        CHECK(vnc_auth("trollvnc", ch, out) && hexs(out, 16) == "f274f5a243dfda6253d8eb67f74a554c");
        CHECK(vnc_keysym('A') == 'a' && vnc_keysym(VK_OEM_1) == ';' && vnc_keysym(VK_RETURN) == 0xFF0D && vnc_keysym(VK_CONTROL) == 0xFFEB &&
              vnc_keysym(VK_F5) == 0xFFC2 && vnc_keysym(VK_LWIN) == 0);
        CHECK(unhex("00ff7a") == string("\0\xff\x7a", 3) && unhex("zz").empty() && dpapi(dpapi("bí mật", true), false) == "bí mật");
        auto clen = [](std::vector<uint8_t>& m, size_t k) {
            m.push_back((uint8_t)((k & 0x7F) | (k > 0x7F ? 0x80 : 0)));
            if (k > 0x7F) m.push_back((uint8_t)((k >> 7 & 0x7F) | (k > 0x3FFF ? 0x80 : 0)));
            if (k > 0x3FFF) m.push_back((uint8_t)(k >> 14));
        };
        z_stream zs[2]{};
        deflateInit(&zs[0], 6), deflateInit(&zs[1], 6);
        auto zsync = [&zs](int id, const std::vector<uint8_t>& raw) {  // như máy chủ: nén tiếp luồng cũ, đẩy ra bằng Z_SYNC_FLUSH
            std::vector<uint8_t> o(raw.size() + 64);
            zs[id].next_in = (Bytef*)raw.data(), zs[id].avail_in = (uInt)raw.size();
            zs[id].next_out = o.data(), zs[id].avail_out = (uInt)o.size();
            deflate(&zs[id], Z_SYNC_FLUSH);
            o.resize(o.size() - zs[id].avail_out);
            return o;
        };
        auto same = [](const std::vector<uint8_t>& rgb, const std::vector<uint32_t>& px) {
            bool ok = px.size() * 3 == rgb.size();
            for (size_t i = 0; ok && i < px.size(); i++)
                ok = px[i] == (0xFF000000u | rgb[i * 3] << 16 | rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2]);
            return ok;
        };
        Tight t;
        std::vector<uint32_t> px;
        msg = {0x80, 10, 20, 30}, pos = 0;  // cả ô một màu
        CHECK(t.rect(reader(msg, pos), 3, 2, px) && px.size() == 6 && px[5] == 0xFF0A141E);
        std::vector<uint8_t> rgb(4 * 3 * 3);
        for (size_t i = 0; i < rgb.size(); i++) rgb[i] = (uint8_t)(i * 7);
        for (int k = 0; k < 3; k++) {  // ô 2 nối tiếp luồng của ô 1; trước ô 3 máy chủ reset luồng 0 rồi nén lại từ đầu
            if (k == 2) deflateEnd(&zs[0]), zs[0] = {}, deflateInit(&zs[0], 6);
            auto z = zsync(0, rgb);
            msg = {(uint8_t)(k == 2 ? 0x01 : 0x00)}, clen(msg, z.size()), msg.insert(msg.end(), z.begin(), z.end()), pos = 0;
            CHECK(t.rect(reader(msg, pos), 4, 3, px) && pos == msg.size() && same(rgb, px));
            for (auto& c : rgb) c += 3;
        }
        msg = {0x40, 1, 1, 1, 2, 3, 200, 201, 202, 0b10100000, 0b01000000, 0, 0b10000000}, pos = 0;  // bảng 2 màu, 1 bit/điểm
        CHECK(t.rect(reader(msg, pos), 10, 2, px) && px[0] == 0xFFC8C9CA && px[1] == 0xFF010203 && px[2] == 0xFFC8C9CA &&
              px[8] == 0xFF010203 && px[9] == 0xFFC8C9CA && px[10] == 0xFF010203 && px[18] == 0xFFC8C9CA && px[19] == 0xFF010203);
        std::vector<uint8_t> res(3 * 2 * 3, 0);
        res[0] = 10, res[1] = 20, res[2] = 30;  // gradient: chỉ điểm đầu có phần dư nên cả ô thành một màu
        auto z = zsync(1, res);
        msg = {0x50, 2}, clen(msg, z.size()), msg.insert(msg.end(), z.begin(), z.end()), pos = 0;
        CHECK(t.rect(reader(msg, pos), 3, 2, px) && std::all_of(px.begin(), px.end(), [](uint32_t c) { return c == 0xFF0A141E; }));
        string j = unhex(  // JPEG 16×8 màu (200, 100, 50) tạo bằng Pillow
            "ffd8ffe000104a46494600010100000100010000ffdb0043000302020302020303030304030304050805050404050a070706080c0a0c0c0b0a0b0b0d0e12"
            "100d0e110e0b0b1016101113141515150c0f171816141812141514ffdb00430103040405040509050509140d0b0d14141414141414141414141414141414"
            "14141414141414141414141414141414141414141414141414141414141414141414ffc00011080008001003012200021101031101ffc4001500010100000000"
            "000000000000000000000004ffc40014100100000000000000000000000000000000ffc4001501010100000000000000000000000000000708ffc4001411010000"
            "0000000000000000000000000000ffda000c03010002110311003f0090007a907fffd9");
        msg = {0x90}, clen(msg, j.size()), msg.insert(msg.end(), j.begin(), j.end()), pos = 0;
        auto close_to = [](uint32_t c) { return abs((int)(c >> 16 & 255) - 200) < 6 && abs((int)(c >> 8 & 255) - 100) < 6 && abs((int)(c & 255) - 50) < 6; };
        CHECK(t.rect(reader(msg, pos), 16, 8, px) && close_to(px[0]) && close_to(px[127]));
        msg = {0xA0}, pos = 0;
        CHECK(!t.rect(reader(msg, pos), 4, 4, px));  // PNG của TightPNG (không xin) bị từ chối
        deflateEnd(&zs[0]), deflateEnd(&zs[1]);
    }
    // Đường hình UDP: AES-256-GCM (vector tính bằng thư viện cryptography của Python), gói bị sửa, chống phát lại,
    // Reed-Solomon (vector của bản tham chiếu Python), chia khung thành mảnh
    {
        uint8_t k[32];
        for (int i = 0; i < 32; i++) k[i] = (uint8_t)i;
        Gcm g(k);
        const char* pt = "Remote Desk UDP";
        string pk = seal_packet(g, udp::VIDEO, 0x11223344, 5, udp::DOWN, (const uint8_t*)pt, 15);
        CHECK(pk.size() == 45 && hexs((const uint8_t*)pk.data() + 14, 31) == "ece3007a1ac3b52a8603e2c3764b21b88de1d7badc42b837129c7641d41333");
        std::vector<uint8_t> body;
        CHECK(open_packet(g, udp::DOWN, (const uint8_t*)pk.data(), pk.size(), body) && string(body.begin(), body.end()) == pt);
        CHECK(!open_packet(g, udp::UP, (const uint8_t*)pk.data(), pk.size(), body));  // sai hướng = sai nonce
        for (int at : {3, 20, 44}) {  // sửa một bit ở phần đầu, bản mã, nhãn: đều bị từ chối
            pk[at] ^= 1;
            CHECK(!open_packet(g, udp::DOWN, (const uint8_t*)pk.data(), pk.size(), body));
            pk[at] ^= 1;
        }
        Replay r;
        CHECK(!r.check(0) && r.check(5));
        r.accept(5);
        CHECK(!r.check(5) && r.check(4) && r.check(6));
        r.accept(100);
        CHECK(!r.check(5) && !r.check(36) && r.check(37) && !r.check(100) && r.check(101));
        r.accept(37);
        CHECK(!r.check(37) && r.check(38));
        uint8_t d0[] = {1, 2, 3, 4}, d1[] = {0x10, 0x20, 0x30, 0x40}, d2[] = {0xAA, 0xBB, 0xCC, 0xDD};
        std::vector<std::vector<uint8_t>> par;
        rs_parity({d0, d1, d2}, 3, 2, 4, par);
        CHECK(hexs(par[0].data(), 4) == "565ed50a" && hexs(par[1].data(), 4) == "d66d1018");
        std::vector<std::vector<uint8_t>> sh;
        udp_shards(7, string(3000, 'x'), sh);  // 3000 byte: 3 mảnh dữ liệu (1200, 1200, 600 + đệm) + 1 mảnh dư
        CHECK(sh.size() == 4 && sh[0].size() == udp::VHDR + udp::SHARD && get_be(&sh[3][0], 4) == 7 && get_be(&sh[3][4], 4) == 3000);
        CHECK(sh[3][10] == 3 && sh[3][11] == 3 && sh[3][12] == 1 && sh[2][udp::VHDR + 599] == 'x' && sh[2][udp::VHDR + 600] == 0);
        udp_shards(8, string(500000, 'y'), sh);  // khung khoá lớn: 3 khối (200 + 200 + 17 mảnh dữ liệu)
        CHECK(sh.size() == 240 + 240 + 21 && sh[480][8] == 2 && sh[480][9] == 3 && sh[480][11] == 17 && sh[480][12] == 4);
        // Phía xem: mỗi khối mất đúng bằng số mảnh dư, tới lộn xộn và trùng lặp vẫn ra khung nguyên vẹn, đúng thứ tự
        FrameAssembler as;
        std::vector<string> got;
        int asks = 0;
        as.deliver = [&](const string& f) { got.push_back(f); };
        as.need_key = [&] { asks++; };
        std::mt19937 rng(7);
        auto frame = [&](size_t len, bool key) {
            string f(len, 0);
            for (auto& c : f) c = (char)rng();
            f[0] = key;
            return f;
        };
        auto feed = [&](uint32_t no, const string& f, int extra, ULONGLONG now) {  // extra: mất thêm chừng này mảnh nữa mỗi khối
            udp_shards(no, f, sh);
            std::shuffle(sh.begin(), sh.end(), rng);
            std::map<int, int> drop;
            for (auto& x : sh) if (drop[x[8]]++ >= x[12] + extra) as.add(x, now), as.add(x, now);
        };
        string f1 = frame(300000, true), f2 = frame(3000, false), f3 = frame(1, false), f5 = frame(5000, false), f6 = frame(9000, true);
        feed(1, f1, 0, 1000), feed(2, f2, 0, 1010), feed(3, f3, 0, 1020);
        CHECK(got == std::vector<string>({f1, f2, f3}) && as.lost == 0 && as.fixed > 40 && as.last == 3);
        feed(4, frame(4000, false), 1, 1030), feed(5, f5, 0, 1040);
        as.tick(1100);
        CHECK(got.size() == 3 && !asks);  // chưa quá 80 ms: có thể gói chỉ tới trễ
        as.tick(1130);
        CHECK(got.size() == 3 && asks == 1 && as.lost == 1 && as.last == 5);  // khung 5 dựa vào khung 4 đã mất: không hiện
        as.tick(1700);
        CHECK(asks == 2);  // khung khoá xin rồi mà chưa tới: xin lại
        feed(6, f6, 0, 1710);
        CHECK(got.size() == 4 && got[3] == f6);
        for (int at : {4, 8, 9, 10, 11, 12}) {  // phần đầu mảnh vô lý: bỏ qua, không đọc ghi ra ngoài
            udp_shards(7, f2, sh);
            for (auto& x : sh) x[at] ^= 0xFF, as.add(x, 1720);
        }
        as.add({1, 2, 3}, 1720);
        uint32_t newest = as.newest;
        udp_shards(4000000000u, f2, sh);
        as.add(sh[0], 1720);
        CHECK(got.size() == 4 && as.newest == newest);
    }
    // Điều khiển PC khác: tên phím đi rồi về phải ra đúng phím cũ, xoay toạ độ, địa chỉ, danh sách PC đã lưu, hàng đợi gửi
    for (UINT vk : {8u, 9u, 13u, 27u, 32u, 37u, 46u, 91u, 160u, 163u, 164u, 186u, 222u, 65u, 90u, 48u, 57u, 112u, 135u, 96u, 107u, 111u, 144u, 145u}) {
        in.clear();
        CHECK(combo(key_name(vk), true, in) && in.size() == 1 && in[0].ki.wVk == vk);
    }
    in.clear();
    CHECK(!combo("VK1", true, in) && !combo("VK999", true, in) && combo("X2MB", true, in) && in[0].mi.mouseData == XBUTTON2);
    {
        const double seen[4][2] = {{-.5, -.5}, {.5, -.5}, {.5, .5}, {-.5, .5}};  // góc trên trái của PC kia hiện ở đâu khi xoay 0, 90, 180, 270
        for (int r = 0; r < 4; r++) {
            double x = seen[r][0], y = seen[r][1];
            unrotate(x, y, r);
            CHECK(x == -.5 && y == -.5);
        }
        CHECK(addr_norm(" https://192.168.1.5:8443/ ") == "192.168.1.5:8443" && addr_norm("nha.duckdns.org") == "nha.duckdns.org:8443" &&
              addr_norm("a b").empty() && addr_norm("nhà.vn").empty() && addr_norm("x:99999").empty() && addr_norm(":8443").empty() && addr_norm("").empty());
        CHECK(jlist(R"({"addrs":["1.2.3.4:8443","h:1"],"x":["z"]})", "addrs") == std::vector<string>({"1.2.3.4:8443", "h:1"}) && jlist("{}", "addrs").empty());
        CHECK(same_pc({"PC-A", "1.1.1.1:1"}, {"pc-a", "2.2.2.2:2"}) && !same_pc({"A", "1.1.1.1:1"}, {"B", "1.1.1.1:1"}) &&
              same_pc({"", "1.1.1.1:1"}, {"B", "9.9.9.9:1,1.1.1.1:1"}) && !same_pc({"", "1.1.1.1:1"}, {}));
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring dir = g_dir;
        g_dir = std::wstring(tmp) + L"rd_selftest_pcs";
        CreateDirectoryW(g_dir.c_str(), nullptr);
        for (int i = 0; i < PC_MAX + 2; i++) remember_pc({"PC " + std::to_string(i), "10.0.0." + std::to_string(i) + ":8443", "vũ", "c", string(64, 'k'), i & 3});
        remember_pc({"pc 5", "10.0.0.99:8443", "vũ", "c", "k2", 1});
        string raw = read_file(ini_path());
        load_pcs();
        CHECK(g_pcs.size() == PC_MAX && g_pcs[0].name == "pc 5" && g_pcs[0].addrs == "10.0.0.99:8443" && g_pcs[0].user == "vũ" && g_pcs[0].token == "k2" &&
              g_pcs[0].rot == 1 && g_pcs[1].name == "PC 11" && raw.find("kkkk") == string::npos);
        g_pcs.clear();
        DeleteFileW(ini_path().c_str());
        RemoveDirectoryW(g_dir.c_str());
        g_dir = dir;
        View v;
        v.push('m', 1, 1);
        CHECK(v.out.empty());  // chưa vào phiên: không gửi gì
        v.live = true;
        v.push('m', .1, .1), v.push('m', .25, .5), v.key("LMB", true), v.push('m', .3, .3), v.push('r', 3, -4), v.push('r', 2, 1), v.push('w', 0, 120);
        string all;
        for (auto& o : v.out) all += View::json(o);
        CHECK(all == R"({"t":"m","x":0.25000,"y":0.50000}{"t":"k","keys":"LMB","d":1}{"t":"m","x":0.30000,"y":0.30000}{"t":"r","dx":5,"dy":-3}{"t":"w","dx":0,"dy":120})");
    }
    {  // hình thật đi hết đường: mã hoá -> giải mã bằng GPU -> xoay; 4 góc 4 màu phải nằm đúng chỗ và đúng màu
        Encoder e;
        Player p;
        const int W = 640, H = 360, OW = 400, OH = 300;
        const uint32_t col[4] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00};  // trên trái đỏ, trên phải lục, dưới trái lam, dưới phải vàng
        std::vector<uint8_t> px((size_t)W * H * 4), nv((size_t)W * H * 3 / 2);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) ((uint32_t*)px.data())[y * W + x] = col[(y >= H / 2) * 2 + (x >= W / 2)];
        bgra_to_nv12(px.data(), W, H, nv.data(), W, H);
        if (!p.open(nullptr) || !Player::find(false)) printf("giải mã GPU: máy này không có, bỏ qua\n");
        else {
            std::vector<string> o;
            CHECK(e.init(W, H, 30, 8));
            for (int i = 1; i <= 4; i++) CHECK(e.encode(nv.data(), i, i == 1, o));
            e.drain(o, 500);
            for (size_t i = 0; i < o.size(); i++) CHECK(p.feed(o[i].data(), o[i].size(), false, i * 333333));
            CHECK(p.last && p.crop.right - p.crop.left == W && p.crop.bottom - p.crop.top == H);
            D3D11_TEXTURE2D_DESC td{(UINT)OW, (UINT)OH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
            ComPtr<ID3D11Texture2D> rt, st;
            CHECK(SUCCEEDED(p.dev->CreateTexture2D(&td, nullptr, &rt)));
            td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            CHECK(SUCCEEDED(p.dev->CreateTexture2D(&td, nullptr, &st)));
            const int at[4][4] = {{0, 1, 2, 3}, {2, 0, 3, 1}, {3, 2, 1, 0}, {1, 3, 0, 2}};  // màu ở 4 góc nhìn thấy khi xoay 0, 90, 180, 270
            for (p.rot = 0; p.rot < 4; p.rot++) {
                CHECK(p.draw(rt.Get(), OW, OH));
                p.ctx->CopyResource(st.Get(), rt.Get());
                D3D11_MAPPED_SUBRESOURCE m;
                CHECK(SUCCEEDED(p.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)));
                RECT d = p.shown(OW, OH);
                CHECK(p.rot & 1 ? d.top == 0 && d.right - d.left == 169 : d.left == 0 && d.bottom - d.top == 225);
                bool ok = true;
                for (int k = 0; k < 4; k++) {
                    int x = k & 1 ? d.right - 20 : d.left + 20, y = k & 2 ? d.bottom - 20 : d.top + 20;
                    uint32_t c = ((uint32_t*)((uint8_t*)m.pData + y * m.RowPitch))[x], w = col[at[p.rot][k]];
                    for (int b = 0; b < 24; b += 8) ok &= abs((int)(c >> b & 255) - (int)(w >> b & 255)) < 40;
                }
                ok &= (((uint32_t*)m.pData)[1] & 0xFFFFFF) == 0;  // viền ngoài hình là màu đen
                p.ctx->Unmap(st.Get(), 0);
                CHECK(ok);
            }
            p.rot = 0;
            printf("giải mã GPU + xoay: 4 chiều đúng màu\n");
        }
    }
    {  // tiếng đi trọn đường: phát ra loa -> lấy lại bằng loopback. Âm 19 kHz cực nhỏ, tai người không nghe thấy
        std::wstring id;
        if (!speaker(id)) printf("tiếng: máy này không có loa, bỏ qua\n");
        else {
            std::atomic<bool> stop{false}, on{true};
            string got;
            std::thread cap([&] {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                capture_sound(stop, on, [&](const string& m) { return got += m.substr(1), m[0] == SOUND; });
                CoUninitialize();
            });
            Speaker sp;
            Sleep(400);
            bool busy = got.size();  // người dùng đang nghe nhạc, xem phim: tiếng đó lẫn vào nên không so được
            for (int k = 0; k < 80; k++, Sleep(9)) {
                int16_t b[960];
                for (int i = 0; i < 480; i++) b[i * 2] = b[i * 2 + 1] = (int16_t)lround(60 * sin(2 * 3.14159265358979 * 19000 * (k * 480 + i) / 48000));
                sp.play((const char*)b, sizeof b);
            }
            Sleep(300);
            size_t loud = got.size();
            for (int k = 0; k < 30; k++, Sleep(9)) sp.play(string(1920, '\0').data(), 1920);  // loa vẫn chạy nhưng không có tiếng: phải thôi gửi
            stop = true;
            cap.join();
            CHECK(busy || got.size() < loud + 9600 * 4);
            got.resize(loud);
            auto level = [&](double f) {  // Goertzel trên kênh trái
                double c = 2 * cos(2 * 3.14159265358979 * f / 48000), a = 0, b = 0;
                size_t n = got.size() / 4;
                for (size_t i = 0; i < n; i++) {
                    double t = ((const int16_t*)got.data())[i * 2] + c * a - b;
                    b = a, a = t;
                }
                return sqrt(std::max(0.0, a * a + b * b - c * a * b)) / (n / 2.0);
            };
            CHECK(got.size() > 48000 * 4 / 2);
            double hit = level(19000), miss = level(17500);
            printf("tiếng: loa -> loopback %.1f giây, 19 kHz %.1f, nền %.2f%s\n", got.size() / 192000.0, hit, miss, busy ? " (máy đang phát tiếng khác, không so)" : "");
            CHECK(busy || (hit > 5 && hit > 10 * miss));
        }
    }
    // Chụp màn hình (chỉ đọc)
    Capture cap;
    bool can = cap.init();
    if (!can) printf("chụp màn hình: lỗi 0x%08lX, %d màn hình (đang khoá máy, hiện hộp UAC hay tắt màn hình thì không chụp được)\n", (unsigned long)cap.err, cap.outs);
    CHECK(can);
    int got = 0;
    for (int i = 0; i < 20 && cap.bgra.empty(); i++) got = cap.grab(100);
    CHECK(got >= 0 && !cap.bgra.empty());
    cap.cursor(true);
    cap.cursor(false);
    printf("chụp: %dx%d\n", cap.w, cap.h);
    CoUninitialize();
    // Chứng chỉ: tạo, dùng lại, xoá (tên riêng cho test, không đụng chứng chỉ thật)
    bool created;
    delete_cert(ensure_cert(L"RemoteDesk Selftest", {}, created), L"RemoteDesk Selftest");  // lần trước hỏng giữa chừng thì còn sót
    PCCERT_CONTEXT c = ensure_cert(L"RemoteDesk Selftest", {"127.0.0.1", "10.1.2.3"}, created);
    CHECK(c && created && cert_ok(c, {"10.1.2.3"}) && !cert_ok(c, {"10.9.9.9"}));
    PCCERT_CONTEXT c2 = ensure_cert(L"RemoteDesk Selftest", {"127.0.0.1", "10.1.2.200"}, created);  // router cấp IP khác: vẫn chứng chỉ cũ
    CHECK(c2 && !created);
    c = ensure_cert(L"RemoteDesk Selftest", {"127.0.0.1", "192.168.7.9", "100.64.1.2"}, created);  // sang mạng khác: làm mới, nhớ mạng cũ
    CHECK(c && created && cert_ok(c, {"192.168.7.254", "10.1.2.3", "100.64.1.2"}) && !cert_ok(c, {"100.64.1.3"}));
    std::vector<in_addr> known;
    for (int i = 0; i < 9; i++) known = cert_cover({"10.0." + std::to_string(i) + ".5"}, known);
    CHECK(known.size() == 1100 && known[0].s_addr == inet_addr("10.0.8.5"));  // đi nhiều mạng thì bỏ bớt mạng cũ nhất
    {  // nối TLS + WebSocket hai đầu trong cùng tiến trình: ghim đúng chứng chỉ, tin hai chiều, khung hình lớn, mã đóng
        CHECK(tls_cred(g_cred, c) && tls_cred(g_ccred, nullptr));
        SOCKET l = listen_on(0, true);
        sockaddr_in a{};
        int n = sizeof a;
        getsockname(l, (sockaddr*)&a, &n);
        string got;
        std::thread srv([&] {
            SOCKET s = accept(l, nullptr, nullptr);
            {
                Tls t(s);
                int op;
                if (t.handshake() && ws_read(t, op, got)) ws_send(t, 2, string(3000000, 'v')), ws_send(t, 8, string("\x0f\xa1", 2) + "bye");
                ws_read(t, op, got);  // chờ phía kia đọc hết rồi mới đóng
            }
            closesocket(s);
        });
        auto handles = [] { DWORD n = 0; return GetProcessHandleCount(GetCurrentProcess(), &n), n; };  // luồng chạy xong không để rò tay cầm
        std::atomic<int> ran{0};
        DWORD had = handles();
        for (int i = 0; i < 60; i++) go([&](int a, string b) { ran += a + (int)b.size(); }, 1, string("ab"));
        for (int i = 0; i < 400 && (ran < 180 || handles() > had + 20); i++) Sleep(5);
        CHECK(ran == 180 && handles() <= had + 20);
        CHECK(Capture().grab(1) == -1);  // khoá máy giữa lúc phát: init hỏng rồi mà vẫn bị gọi grab, từng làm sập app
        string used, m, hash;
        bool ok = false;
        SOCKET s = connect_any({"127.0.0.1:1", "127.0.0.1:" + std::to_string(ntohs(a.sin_port))}, used, 2000);
        {
            Tls t(s, true);
            int op = 0;
            ok = t.handshake() && ws_send(t, 1, "xin chào") && ws_read(t, op, m) && op == 2 && m == string(3000000, 'v') && !ws_read(t, op, m) && op == 8 &&
                 m == string("\x0f\xa1", 2) + "bye";
            hash = t.peer_hash();
            ws_send(t, 1, "xong");
        }
        srv.join();
        closesocket(s), closesocket(l);
        CHECK(ok && got == "xong" && used.ends_with(std::to_string(ntohs(a.sin_port))));
        CHECK(hash == sha256_hex(string((const char*)c->pbCertEncoded, c->cbCertEncoded)));
        // máy lạ ở địa chỉ cũ (sai chứng chỉ đã ghim): phải dừng ngay sau bắt tay, không gửi khoá đăng nhập
        l = listen_on(0, true), n = sizeof a, got = "chưa";
        getsockname(l, (sockaddr*)&a, &n);
        std::thread fake([&] {
            SOCKET f = accept(l, nullptr, nullptr);
            {
                Tls t(f);
                t.handshake();
                t.fill();
                got = t.plain;
            }
            closesocket(f);
        });
        View v;
        v.pc = {"PC", "127.0.0.1:" + std::to_string(ntohs(a.sin_port)), "u", string(64, '0'), string(64, 'k')};
        std::wstring why;
        int end = view_session(v, why, false);
        fake.join();
        closesocket(l);
        CHECK(end == VE_CERT && got.empty());
        FreeCredentialsHandle(&g_cred), FreeCredentialsHandle(&g_ccred);
    }
    delete_cert(c, L"RemoteDesk Selftest");
    CertFreeCertificateContext(c2);
    CHECK(quality_ok(0, 0) && quality_ok(0, 1600) && !quality_ok(0, 100) && !quality_ok(0, 5000));  // chất lượng chỉnh từ iPhone
    CHECK(quality_ok(1, 75) && !quality_ok(1, 0) && !quality_ok(1, 500) && quality_ok(2, 35) && !quality_ok(2, 0) && !quality_ok(2, 1000));
    CHECK(pick(RATE_V, 5, 35, -1) == -1 && pick(RATE_V, 5, 20, -1) == 2);
    printf("self-test OK\n");
    return 0;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // chụp và bấm theo pixel thật
    timeBeginPeriod(1);
    // Windows 11 bỏ qua timeBeginPeriod và hạ tốc tiến trình khi cửa sổ bị che, thu nhỏ hay ở màn khác (lúc người dùng
    // đang chơi game): Sleep(1) thành 15,6 ms và khung/s tụt còn ~30. Xin giữ độ chính xác bộ đếm giờ và tốc độ đầy đủ.
    PROCESS_POWER_THROTTLING_STATE pt{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                      PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    MFStartup(MF_VERSION);
    ULONG_PTR gdip;
    Gdiplus::GdiplusStartupInput gsi;
    Gdiplus::GdiplusStartup(&gdip, &gsi, nullptr);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe;
    g_dir.resize(g_dir.find_last_of(L"\\/"));
    for (int i = 1; i < argc; i++) {
        string a = argv[i];
        if (a == "--self-test") {
            // exe dạng cửa sổ: chạy từ cmd thì gắn vào console cha để in kết quả
            HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
            if ((!o || GetFileType(o) == FILE_TYPE_UNKNOWN) && AttachConsole(ATTACH_PARENT_PROCESS)) freopen("CONOUT$", "w", stdout);
            return self_test();
        }
        if (a == "--port" && i + 1 < argc) g_port = atoi(argv[++i]);
        if (a == "--test") g_test = true;
        if (a == "--show=min") g_min = true;  // bộ cài mở lại app sau khi tự cập nhật
        if (a == "--data" && i + 1 < argc) g_dir = wide(argv[++i]);  // thư mục dữ liệu riêng (bộ thử tự động)
        if (a == "--theme" && i + 1 < argc) g_force_theme = string(argv[++i]) == "dark";
        if (a == "--upnp-check") {  // chỉ hỏi router (không mở cổng): có UPnP không, IP công khai là gì
            HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
            if ((!o || GetFileType(o) == FILE_TYPE_UNKNOWN) && AttachConsole(ATTACH_PARENT_PROCESS)) freopen("CONOUT$", "w", stdout);
            Igd u;
            string r;
            if (!igd_discover(u)) return printf("Không thấy router UPnP\n"), 1;
            igd_call(u, "GetExternalIPAddress", "", r);
            string ip = xml_tag(r, "NewExternalIPAddress");
            printf("Router: %s:%d%s (%s)\nPC phía router: %s\nIP công khai: %s%s\n", u.host.c_str(), u.port, u.control.c_str(),
                   u.service.c_str(), u.local.c_str(), ip.c_str(), is_private(ip) ? " (KHÔNG công khai: CGNAT/2 lớp router)" : "");
            printf("IP công khai thật của nhà: %s\n", public_ip().c_str());
            return 0;
        }
    }
    auto fail = [](const std::wstring& m) { MessageBoxW(nullptr, m.c_str(), L"Remote Desk", MB_ICONERROR); return 1; };
    load_settings();
    load_pcs();
    g_devfile = g_dir + L"\\remote_devices.txt";
    load_devices();
    bool created;
    if (!setup_tls(L"RemoteDesk Host", created)) return fail(L"Không tạo được chứng chỉ TLS.");
    if (created) logf("Đã tạo chứng chỉ mới (Safari cần cài lại, app iPhone sẽ hỏi tin chứng chỉ mới)");
    g_accfile = g_dir + L"\\remote_account.txt";
    load_account();
    SOCKET l = listen_on(g_port);
    if (l == INVALID_SOCKET) return fail(L"Không mở được cổng " + std::to_wstring(g_port) + L" (có thể app đang chạy rồi).");
    logf("Đang nghe cổng %d", g_port);
    g_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);  // đường hình UDP, cùng số cổng
    sockaddr_in ua{};
    ua.sin_family = AF_INET, ua.sin_port = htons((u_short)g_port), ua.sin_addr.s_addr = htonl(g_test ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(g_udp, (sockaddr*)&ua, sizeof ua)) {
        closesocket(g_udp), g_udp = INVALID_SOCKET;
        logf("Không mở được cổng UDP %d: hình chỉ đi qua TCP", g_port);
    } else {
        int sb = 1 << 20;  // đủ chứa một khung khoá đang giãn ra
        setsockopt(g_udp, SOL_SOCKET, SO_SNDBUF, (char*)&sb, sizeof sb);
        go(udp_loop);
    }
    for (auto& ip : reachable_ips())
        logf("%s: https://%s:%d", is_tailscale(ip) ? "Tailscale (ở ngoài)" : "Safari trong mạng nhà", ip.c_str(), g_port);
    if (!g_test) {
        mdns_register();
        mdns_browse(L"_rfb._tcp.local", rfb_resolved, "Không dò được iPhone (TrollVNC) qua Bonjour; nhập địa chỉ bằng tay");
        mdns_browse(L"_remotedesk._tcp.local", pc_resolved, "Không dò được PC khác trong mạng; nhập địa chỉ bằng tay");
        go(remote_loop);
        go(update_loop);
    }
    go([l] {
        for (;;) {  // khách bỏ đi đúng lúc vừa gọi tới thì accept báo lỗi: nhận khách kế tiếp chứ không thôi nghe
            SOCKET s = accept(l, nullptr, nullptr);
            if (s == INVALID_SOCKET) Sleep(50);
            else if (!go(client_thread, s)) closesocket(s);
        }
    });
    run_ui();
    ExitProcess(0);  // các phiên đang chạy dở: thoát luôn
}
