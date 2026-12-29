"""Thử app PC (remote_host.exe) điều khiển PC khác, với PC giả của web_client_test.py.

Mọi cửa sổ nằm trên một desktop Windows riêng, ẩn (xem hidden), nên không hiện gì và không giành focus của người đang dùng máy.
App chạy với --test: chỉ nghe 127.0.0.1, không quảng bá, không đụng clipboard, tay cầm, loa thật. Chuột phím giả bằng PostMessage
thẳng vào cửa sổ đó, không đụng chuột phím thật.
Chạy: bash build_host.sh && python tests/pc_view_test.py [--shots thư_mục]
"""
import asyncio, contextlib, ctypes, ctypes.wintypes as wt, hashlib, io, json, os, pathlib, shutil, struct, subprocess, sys, tempfile, time

import aiohttp, numpy as np
from PIL import Image
from web_client_test import COLORS, CORNERS, ROOT, FakePC, UdpPC, corner_xy, h264_frame, hidden

u, g = ctypes.windll.user32, ctypes.windll.gdi32
u.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
for f in (g.CreateCompatibleBitmap, g.CreateCompatibleDC, g.SelectObject, u.GetDC):
    f.restype = ctypes.c_void_p
u.PostMessageW.argtypes = u.SendMessageW.argtypes = (wt.HWND, wt.UINT, ctypes.c_size_t, ctypes.c_ssize_t)
u.SendMessageW.restype, u.GetSubMenu.restype = ctypes.c_ssize_t, wt.HMENU
u.GetMenuItemCount.argtypes, u.GetSubMenu.argtypes, u.GetMenuState.argtypes = [wt.HMENU], [wt.HMENU, ctypes.c_int], [wt.HMENU, wt.UINT, wt.UINT]
u.GetMenuStringW.argtypes = [wt.HMENU, wt.UINT, wt.LPWSTR, ctypes.c_int, wt.UINT]
WM_COMMAND, WM_SETTEXT, WM_CLOSE, WM_KILLFOCUS = 0x111, 0x0C, 0x10, 0x08
ID_SAVE, ID_PCADD, ID_VROT, ID_VFULL, ID_VGAME, ID_VQUAL, ID_VCLOSE, ID_VSOUND, ID_SEG, ID_NAV, ID_PCGO = 104, 130, 131, 132, 133, 134, 135, 136, 200, 300, 400
RES, FPS, RATE, HEVC, DISP, CLIP, ARROW = range(10, 17)  # nhóm phân đoạn trong bảng Chất lượng


def windows(pid, cls, parent=None):
    out = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def cb(h, _):
        p, name = wt.DWORD(), ctypes.create_unicode_buffer(64)
        u.GetWindowThreadProcessId(h, ctypes.byref(p))
        u.GetClassNameW(h, name, 64)
        if p.value == pid and name.value == cls:
            out.append(h)
        return True

    u.EnumChildWindows(parent, cb, 0) if parent else u.EnumWindows(cb, 0)
    return out


def text(h):
    b = ctypes.create_unicode_buffer(300)
    u.SendMessageW(h, 0x0D, 300, ctypes.addressof(b))
    return b.value


def size(h):
    r = wt.RECT()
    u.GetClientRect(h, ctypes.byref(r))
    return r.right, r.bottom


def shot(h, whole=False):
    """Hình của một cửa sổ (kể cả nội dung vẽ bằng GPU), không cần cửa sổ hiện trên màn."""
    r = wt.RECT()
    (u.GetWindowRect if whole else u.GetClientRect)(h, ctypes.byref(r))
    w, hh = r.right - r.left, r.bottom - r.top
    dc = u.GetDC(None)
    m = g.CreateCompatibleDC(ctypes.c_void_p(dc))
    bmp = g.CreateCompatibleBitmap(ctypes.c_void_p(dc), w, hh)
    old = g.SelectObject(ctypes.c_void_p(m), ctypes.c_void_p(bmp))
    u.PrintWindow(h, ctypes.c_void_p(m), 2 | (0 if whole else 1))
    head = np.zeros(40, np.uint8)
    head[:4].view("<u4")[0], head[4:12].view("<i4")[:] = 40, (w, -hh)
    head[12:16].view("<u2")[:] = (1, 32)
    a = np.zeros((hh, w, 4), np.uint8)
    g.GetDIBits(ctypes.c_void_p(m), ctypes.c_void_p(bmp), 0, hh, a.ctypes.data_as(ctypes.c_void_p), head.ctypes.data_as(ctypes.c_void_p), 0)
    g.SelectObject(ctypes.c_void_p(m), ctypes.c_void_p(old))
    g.DeleteObject(ctypes.c_void_p(bmp)), g.DeleteDC(ctypes.c_void_p(m)), u.ReleaseDC(None, ctypes.c_void_p(dc))
    return a[:, :, 2::-1].astype(int)


def menu_items(m):
    """[(nhãn, đang chọn, [mục con])] của một menu đang mở; vạch ngăn có nhãn rỗng."""
    out = []
    for i in range(u.GetMenuItemCount(m)):
        b, sub = ctypes.create_unicode_buffer(100), u.GetSubMenu(m, i)
        u.GetMenuStringW(m, i, b, 100, 0x400)
        out.append((b.value, bool(u.GetMenuState(m, i, 0x400) & 8), menu_items(sub) if sub else []))
    return out


async def until(f, what, secs=8):
    end = time.time() + secs
    while time.time() < end:
        if r := f():
            return r
        await asyncio.sleep(0.03)
    raise AssertionError("chờ mãi không thấy: " + what)


class App:
    def __init__(self, data, port):
        self.data = data
        # có sẵn tài khoản để app không mở hộp "Tạo tài khoản" lúc khởi động; một thiết bị đã đăng nhập; hình nền mẫu
        (data / "remote_account.txt").write_text("demo\n" + "0" * 32 + "\n600000\n" + "0" * 64 + "\n")
        (data / "remote_devices.txt").write_text(hashlib.sha256(b"d" * 64).hexdigest() + "\n")
        Image.new("RGB", (2560, 1440), (200, 90, 30)).save(data / "wall.jpg", quality=95)
        self.port, self.asking = port, False  # asking: đang mở hộp hỏi của Windows (MessageBox), loại này luôn tự kích hoạt
        self.log = open(data / "log.txt", "wb")
        self.p = subprocess.Popen([ROOT / "remote_host.exe", "--test", "--data", str(data), "--port", str(port), "--theme", "light"], stdout=self.log)

    async def start(self):
        self.main = (await until(lambda: windows(self.p.pid, "RemoteDeskHost"), "cửa sổ chính"))[0]
        await until(lambda: u.IsWindowVisible(self.main), "cửa sổ chính hiện ra")
        return self

    def cmd(self, h, i):
        u.PostMessageW(h, WM_COMMAND, i, 0)

    def view(self):
        return next(iter(windows(self.p.pid, "RemoteDeskView")), None)

    def video(self):
        v = self.view()
        return v and next((h for h in windows(self.p.pid, "RemoteDeskVideo", v) if u.IsWindowVisible(h)), None)

    def dialog(self):
        return next(iter(windows(self.p.pid, "RemoteDeskAccount")), None)

    async def login(self, addr, user, pw):
        d = await until(self.dialog, "hộp đăng nhập")
        e = await until(lambda: (x := windows(self.p.pid, "Edit", d)) and len(x) == 3 and x, "ô nhập")
        for h, t in zip(e, (addr, user, pw)):
            b = ctypes.create_unicode_buffer(t)
            u.SendMessageW(h, WM_SETTEXT, 0, ctypes.addressof(b))
        self.cmd(d, ID_SAVE)
        await until(lambda: self.dialog() != d, "hộp đăng nhập đóng")

    def panel(self):
        return next(iter(windows(self.p.pid, "RemoteDeskPanel")), None)

    def info(self):  # thông số và tình hình gửi file: trên thanh công cụ, cửa sổ hẹp thì ở tiêu đề; đủ hơn trong bảng Chất lượng
        tops = [h for h in (self.view(), self.panel()) if h]
        return " ".join(text(h) for h in [*tops, *(s for t in tops for s in windows(self.p.pid, "Static", t))])

    def chosen(self):
        """Mức đang chọn của từng nhóm trong bảng Chất lượng; nhóm không có mức nào sáng (giá trị lẻ) thì không có mặt."""
        out = {}
        for h in windows(self.p.pid, "Button", self.panel()):
            name, mark, _ = text(h).partition(", đang chọn")
            if mark:
                out[(u.GetDlgCtrlID(h) - ID_SEG) // 10] = name
        return out

    async def pick(self, grp, i, name):
        self.cmd(self.panel(), ID_SEG + grp * 10 + i)
        await until(lambda: self.chosen().get(grp) == name, f"mức {name} sáng lên")

    async def context(self, h, take=None):
        """Mở menu chuột phải của một máy trong lưới (như Shift+F10), chọn mục thứ take bằng phím mũi tên rồi Enter; None thì Esc."""
        link = ctypes.windll.kernel32.GetCurrentThreadId(), u.GetWindowThreadProcessId(self.main, None)
        u.AttachThreadInput(*link, True)
        u.SetKeyboardState((ctypes.c_ubyte * 256)())  # người ngồi ở máy đang giữ nút chuột thì menu của Windows bỏ qua bàn phím
        try:
            u.PostMessageW(self.main, 0x7B, h, -1)
            pop = (await until(lambda: windows(self.p.pid, "#32768"), "menu của một máy"))[0]
            items = [t for t, *_ in menu_items(u.SendMessageW(pop, 0x1E1, 0, 0))]  # MN_GETHMENU
            for vk in [0x1B] if take is None else [0x28] * (take + 1) + [0x0D]:
                u.PostMessageW(self.main, 0x100, vk, 1)
            await until(lambda: not windows(self.p.pid, "#32768"), "menu đóng")
            return items
        finally:
            u.AttachThreadInput(*link, False)

    def mouse(self, msg, x, y, wp=0):
        u.PostMessageW(self.video(), msg, wp, int(y) << 16 | int(x) & 0xFFFF)

    def key(self, vk, down, ext=False):
        scan = u.MapVirtualKeyW(vk, 0)
        u.PostMessageW(self.video(), 0x100 if down else 0x101, vk, 1 | scan << 16 | (1 << 24 if ext else 0) | (0 if down else 3 << 30))


@contextlib.asynccontextmanager
async def running(port):
    """App chạy thử và PC giả. Với --test, app không được tự kích hoạt cửa sổ của mình (giành focus), dù chỉ một lúc."""
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="rdview"))
    pc = FakePC()
    await pc.start(tmp)
    app = App(tmp, port)
    stolen = []

    async def guard():
        await app.start()
        tid, info = u.GetWindowThreadProcessId(app.main, None), (ctypes.c_uint64 * 9)(72)  # GUITHREADINFO: [1] cửa sổ kích hoạt, [2] có focus
        while not app.asking:
            if u.GetGUIThreadInfo(tid, info) and (info[1] or info[2]):
                stolen.append(text(info[1] or info[2]))
            await asyncio.sleep(0.01)

    watch = asyncio.create_task(guard())
    try:
        yield tmp, pc, await app.start()
        assert not stolen, f"chạy thử không được giành focus: {stolen[:3]}"
        u.PostMessageW(app.main, WM_CLOSE, 0, 0)
        assert app.p.wait(5) == 0
    except BaseException:
        app.log.flush()
        print((tmp / "log.txt").read_text("utf-8", "replace")[-1500:])
        raise
    finally:
        watch.cancel()
        app.p.kill()
        await pc.runner.cleanup()
        app.log.close()
        shutil.rmtree(tmp, ignore_errors=True)


async def drain(pc, n=0):
    """Các tin PC kia nhận được từ lần lấy trước: chờ đủ n tin (máy có thể đang bận), rồi thêm 0,15 giây để bắt cả tin thừa."""
    await until(lambda: len(pc.msgs) >= n, f"{n} tin từ cửa sổ điều khiển")
    await asyncio.sleep(0.15)
    return pc.take()


async def look(shots=None):
    """Đăng nhập, xoay, chuột phím, toàn màn hình, tiếng."""
    def save(name, h):
        if shots:
            Image.fromarray(shot(h, True).astype(np.uint8)).save(pathlib.Path(shots) / (name + ".png"))

    async with running(18461) as (tmp, pc, app):
        addr = f"127.0.0.1:{pc.port}"
        # trang đầu: PC này là màn hình mang hình nền của nó. Thiết bị đã đăng nhập xin được hình đó, máy lạ thì không
        near = lambda img, x, y, want: abs(img[y, x] - want).max() < 12
        await until(lambda: near(shot(app.main), 250, 150, (200, 90, 30)), "hình nền của máy này")
        async with aiohttp.ClientSession() as http:
            url = f"https://127.0.0.1:{app.port}/art?id=wall"
            async with http.get(url, ssl=False, headers={"X-Token": "d" * 64}) as r:
                img = Image.open(io.BytesIO(await r.read())).convert("RGB")
                assert r.status == 200 and img.size == (1280, 720) and near(np.array(img).astype(int), 640, 360, (200, 90, 30)), (r.status, img.size)
            async with http.get(url, ssl=False) as r:
                assert r.status == 401, r.status
            # desktop ẩn của bài thử không chụp được màn hình, y như lúc PC khoá: PC phải giữ phiên và nói lý do
            async with http.ws_connect(f"https://127.0.0.1:{app.port}/ws", ssl=False) as s:
                await s.send_json({"token": "d" * 64})
                assert (await s.receive_json())["t"] == "hello"
                why, end = [], time.time() + 2.5
                while time.time() < end:
                    await s.send_json({"t": "ping", "c": 1})
                    m = await s.receive(5)
                    assert m.type in (aiohttp.WSMsgType.TEXT, aiohttp.WSMsgType.BINARY), f"PC bỏ phiên khi chưa chụp được màn hình: {m}"
                    why += ["có hình"] if m.type == aiohttp.WSMsgType.BINARY else [json.loads(m.data).get("dark", "")]
                    await asyncio.sleep(.1)
                assert "PC đang khoá" in why[-1] or "có hình" in why, why[-1]
        print("hình nền: đúng, chỉ đưa cho thiết bị đã đăng nhập; chưa chụp được màn hình thì giữ phiên")
        save("pc_empty", app.main)
        # đăng nhập: địa chỉ sai, mật khẩu sai, rồi đúng
        app.cmd(app.main, ID_PCADD)
        d = await until(app.dialog, "hộp đăng nhập")
        save("pc_login", d)
        app.cmd(d, ID_SAVE)
        await until(lambda: any("Nhập địa chỉ" in text(h) for h in windows(app.p.pid, "Static", d)), "báo thiếu địa chỉ")
        await app.login(addr, "demo", "sai")
        d = await until(app.dialog, "hộp đăng nhập mở lại khi sai mật khẩu")
        await until(lambda: any("Sai tên hoặc mật khẩu" in text(h) for h in windows(app.p.pid, "Static", d)), "báo sai mật khẩu")
        assert app.view() is None and pc.auth[-1]["pass"] == "sai" and pc.auth[-1]["token"] == ""
        await app.login(addr, "demo", "matkhau12")
        video = await until(app.video, "hình của PC kia")
        a = pc.auth[-1]
        assert a["user"] == "demo" and a["pass"] == "matkhau12" and a["fw"] >= 640, a
        await until(lambda: "PC-THU" in text(app.view()), "tiêu đề có tên PC kia")
        print("đăng nhập: báo lỗi đúng, vào được, hiện tên PC kia")

        # xoay bằng nút: 4 góc đúng màu; chuột tới góc nào thì PC kia nhận đúng góc đó
        for rot in (0, 1, 2, 3):
            await asyncio.sleep(0.25)

            def right():
                img = shot(video)
                at = {c: corner_xy(img.shape[1], img.shape[0], rot, c) for c in COLORS}
                return all(abs(img[int(y), int(x)] - COLORS[c]).max() < 60 for c, (x, y) in at.items())

            await until(right, f"4 góc đúng màu khi xoay {rot * 90} độ")
            w, h = size(video)
            pc.take()
            for c, (x, y) in {"R": (0, 0), "G": (1, 0), "B": (0, 1), "Y": (1, 1)}.items():
                app.mouse(0x200, *corner_xy(w, h, rot, c))
                m = await drain(pc, 1)
                assert len(m) == 1 and m[0]["t"] == "m" and abs(m[0]["x"] - x) < 0.07 and abs(m[0]["y"] - y) < 0.07, (rot, c, m)
            assert (w > h) == (rot % 2 == 0) or w == size(app.view())[0], "cửa sổ phải đổi dáng theo chiều xoay"
            await until(lambda: "khung/s" in app.info(), "thông số")
            save(f"view_{rot * 90}", app.view())
            app.cmd(app.view(), ID_VROT)
        print("xoay: hình và chuột đúng cả 4 chiều")

        # PC kia khoá màn hình: nói lý do thay cho hình đứng im; mở khoá thì hình hiện lại
        pc.hold, pc.dark = True, "PC đang khoá hoặc Windows đang hỏi quyền quản trị. Mở khoá hay trả lời ngay trên PC, hình sẽ tự hiện lại."
        await until(lambda: not app.video(), "cất hình khi PC kia khoá")
        await until(lambda: (shot(app.view()) > 200).all(2).sum() > 200, "chữ nói lý do")
        save("view_dark", app.view())
        pc.hold, pc.dark = False, None
        assert await until(app.video, "hình hiện lại khi mở khoá") == video
        print("PC kia khoá màn hình: nói lý do, mở khoá thì có hình lại")

        # nút chuột, cuộn, phím; phím tắt không lọt sang PC kia; mất focus thì thả phím đang giữ
        await drain(pc)
        w, h = size(video)
        for msg, wp in ((0x201, 1), (0x202, 0), (0x204, 2), (0x205, 0), (0x20B, 1 << 16), (0x20C, 1 << 16)):
            app.mouse(msg, w // 2, h // 2, wp)
        u.PostMessageW(video, 0x20A, 120 << 16, 0)
        app.key(0x57, True), app.key(0x57, True), app.key(0x57, False), app.key(0x11, True, ext=True), app.key(0x11, False, ext=True), app.key(0x90, True)
        app.key(0x90, False)
        k = [(m.get("keys") or m["dy"], m.get("d")) for m in await drain(pc, 14) if m["t"] != "m"]
        assert k == [("LMB", 1), ("LMB", 0), ("RMB", 1), ("RMB", 0), ("X1MB", 1), ("X1MB", 0), (120, None),
                     ("W", 1), ("W", 1), ("W", 0), ("RCTRL", 1), ("RCTRL", 0), ("VK144", 1), ("VK144", 0)], k
        for vk in (0x11, 0x12, 0x10, 0x52):
            app.key(vk, True)
        app.key(0x52, False)
        assert [m["keys"] for m in await drain(pc, 3) if m["t"] == "k"] == ["LCTRL", "LALT", "LSHIFT"], "phím R của phím tắt không được gửi"
        u.PostMessageW(video, WM_KILLFOCUS, 0, 0)
        assert [(m["keys"], m["d"]) for m in await drain(pc, 3) if m["t"] == "k"] == [("LCTRL", 0), ("LALT", 0), ("LSHIFT", 0)], "mất focus phải nhả phím"
        img, (w, h) = shot(video), size(video)
        x, y = corner_xy(w, h, 1, "R")
        assert abs(img[int(y), int(x)] - COLORS["R"]).max() < 60, "Ctrl+Alt+Shift+R phải xoay 90 độ"
        print("chuột, phím, phím tắt: đúng")

        # toàn màn hình: thanh công cụ hiện vài giây kèm cách thoát rồi tự ẩn; chạm mép trên thì hiện, rời ra thì ẩn
        app.cmd(app.view(), ID_VFULL)
        await until(lambda: size(video) == size(app.view()), "hình phủ cả màn")
        bar = lambda: any(u.IsWindowVisible(b) for b in windows(app.p.pid, "Button", app.view()))
        assert bar() and "Ctrl+Alt+Shift+F" in app.info(), app.info()
        save("view_full", app.view())
        await until(lambda: not bar(), "thanh công cụ tự ẩn")
        app.cmd(app.view(), ID_VGAME)  # chuột game: không gửi vị trí con trỏ, thanh công cụ không hiện khi chạm mép trên
        await until(lambda: "Ctrl+Alt+Shift+M" in app.info(), "cách thả chuột")
        await drain(pc)
        app.mouse(0x200, 300, 0)
        assert (k := await drain(pc)) == [] and not bar(), ("chuột game", k)
        app.cmd(app.view(), ID_VGAME)
        await until(lambda: "Ctrl+Alt+Shift+M" not in text(app.view()), "chuột thường")
        app.mouse(0x200, 300, 0)
        await until(bar, "thanh công cụ khi chạm mép trên")
        app.mouse(0x200, 300, 200)
        await until(lambda: not bar(), "thanh công cụ ẩn lại")
        app.cmd(app.view(), ID_VFULL)
        await until(lambda: bar() and size(video)[1] < size(app.view())[1], "cửa sổ trở lại như cũ")
        print("toàn màn hình: đúng")

        # tiếng: tới đủ, đúng từng mẫu, đúng thứ tự; tắt thì báo PC kia thôi gửi
        raw = np.fromfile(tmp / "sound.raw", "<i2")
        raw = raw[: len(raw) // 960 * 960].reshape(-1, 2)
        n = np.arange(len(raw)) % 30000
        assert a["audio"] is True and len(raw) > 48000 and (raw[:, 0] == n).all() and (raw[:, 1] == -n).all(), "tiếng bị mất hoặc sai mẫu"
        await drain(pc)
        for want in ("tắt", "bật"):
            app.cmd(app.view(), ID_VSOUND)
            m = await drain(pc, 1)
            assert [k for k in m if k["t"] == "audio"] == [{"t": "audio", "on": int(want == "bật")}], m
            assert any(text(b) == "Tiếng: " + want for b in windows(app.p.pid, "Button", app.view()))
        print(f"tiếng: đúng từng mẫu trong {len(raw) / 48000:.1f} giây, bật/tắt đúng")

        # bảng Chất lượng: mở ra thì thả phím đang giữ, sáng đúng mức đang dùng, chọn mức nào thì PC kia nhận đúng mức đó
        await drain(pc)
        app.key(0x57, True)
        app.cmd(app.view(), ID_VQUAL)
        await until(app.panel, "bảng Chất lượng")
        hevc = a["hevc"]  # máy này không giải mã được HEVC thì bảng không có hàng Mã hoá
        want = {FPS: "60", RATE: "20", DISP: "Chính", CLIP: "Bật", ARROW: "Ẩn"} | ({HEVC: "HEVC"} if hevc else {})
        await until(lambda: app.chosen() == want, "mức PC kia đang dùng")
        assert "Độ phân giải: 1600 px" in app.info() and f"Đang nhận {640}×{360} HEVC" in app.info(), app.info()
        assert [(k["keys"], k["d"]) for k in await drain(pc, 2)] == [("W", 1), ("W", 0)]
        save("view_panel", app.panel())
        for grp, i, name, want in ((RES, 2, "1440p", {"w": 2560}), (RES, 3, "Gốc", {"w": 0}), (FPS, 3, "120", {"fps": 120}), (RATE, 0, "5", {"mbps": 5}),
                                   (DISP, 1, "Thứ 2", {"disp": 1}), *([(HEVC, 0, "H.264", {"hevc": 0})] if hevc else [])):
            await app.pick(grp, i, name)
            assert (k := await drain(pc, 1)) == [{"t": "quality", **want}], (name, k)
        hides = lambda: u.SendMessageW(video, 0x20, video, 0x2000001)  # WM_SETCURSOR trong hình: 1 = giấu con trỏ của máy này
        await app.pick(CLIP, 0, "Tắt")
        await app.pick(ARROW, 1, "Hiện")
        assert (k := await drain(pc, 1)) == [{"t": "clip", "on": 0}] and not hides(), k
        await app.pick(CLIP, 1, "Bật")
        await app.pick(ARROW, 0, "Ẩn")
        assert (k := await drain(pc, 1)) == [{"t": "clip", "on": 1}] and hides(), k
        for close in (lambda: app.cmd(app.view(), ID_VQUAL), lambda: app.cmd(app.panel(), 2)):  # bấm lại nút, phím Esc
            close()
            await until(lambda: not app.panel(), "bảng đóng")
            app.cmd(app.view(), ID_VQUAL)
            await until(app.panel, "bảng mở lại")
        app.cmd(app.view(), ID_VCLOSE)
        await until(lambda: not app.view() and not app.panel(), "đóng cửa sổ thì bảng cũng đóng")
        print("bảng Chất lượng: đúng")

        # lưới máy khác: PC vừa vào mang hình nền của nó; bấm đúp chỉ vào một lần; menu của máy: quên thì phải hỏi lại
        cell = await until(lambda: next((h for h in windows(app.p.pid, "Button", app.main) if text(h) == "PC-THU, Đang bật"), None), "PC-THU trong lưới")
        await until(lambda: near(shot(cell), size(cell)[0] // 2, 50, (40, 160, 90)), "hình nền của PC-THU")
        saved = list((tmp / "hinh_nen").iterdir())
        assert len(saved) == 1 and saved[0].read_bytes() == pc.wall.getvalue(), saved
        save("pc_grid", app.main)
        n = len(pc.auth)
        app.cmd(app.main, 5 << 16 | ID_PCGO)  # BN_DBLCLK
        assert await app.context(cell) == ["Kết nối", "Quên máy này…"] and len(pc.auth) == n
        await app.context(cell, 0)
        await until(app.video, "vào lại từ menu")
        app.cmd(app.view(), ID_VCLOSE)
        await until(lambda: not app.view(), "đóng cửa sổ")
        app.asking = True
        await app.context(cell, 1)
        ask = await until(lambda: next(iter(windows(app.p.pid, "#32770")), None), "hỏi trước khi quên")
        assert text(ask) == "Quên PC-THU?" and saved[0].exists()
        app.cmd(ask, 6)
        await until(lambda: not u.IsWindowVisible(cell) and not saved[0].exists(), "đã quên cả hình nền")
        print("lưới máy khác: đúng")


async def link(shots=None):
    """Chép dán, file, tay cầm, đường UDP, rớt mạng rồi nối lại. Cửa sổ xoay 90 độ suốt."""
    def save(name, h):
        if shots:
            Image.fromarray(shot(h, True).astype(np.uint8)).save(pathlib.Path(shots) / (name + ".png"))

    async with running(18462) as (tmp, pc, app):
        app.cmd(app.main, ID_PCADD)
        await app.login(f"127.0.0.1:{pc.port}", "demo", "matkhau12")
        video, a = await until(app.video, "hình của PC kia"), pc.auth[-1]
        app.cmd(app.view(), ID_VROT)
        # chép dán chung: hai chiều, giữ dấu và xuống dòng, chữ vừa nhận không bị gửi vòng lại (chạy thử dùng clip.txt thay clipboard thật)
        clip = tmp / "clip.txt"
        assert a["clip"] is True
        clip.write_bytes("Chép từ máy này\r\n\"dòng 2\"\t".encode())
        u.PostMessageW(app.main, 0x31D, 0, 0)
        assert (m := [k for k in await drain(pc, 1) if k["t"] == "clip"]) == [{"t": "clip", "s": "Chép từ máy này\r\n\"dòng 2\"\t"}], m
        await pc.socks[-1].send_str(json.dumps({"t": "clip", "s": "từ PC kia\nđẹp 😀"}))
        await until(lambda: clip.read_bytes().decode() == "từ PC kia\r\nđẹp 😀", "chữ chép ở PC kia")
        assert [k for k in await drain(pc) if k["t"] == "clip"] == [], "không được gửi vòng lại"
        print("chép dán chung: đúng cả hai chiều")

        # file: thả vào hình thì gửi sang PC kia; PC kia gửi thì tự tải về
        big = tmp / "ảnh đẹp 1+1.bin"
        big.write_bytes(bytes(range(256)) * 12000)
        names = f"{tmp / 'log.txt'}\0{big}\0{tmp}\0\0".encode("utf-16le")
        k = ctypes.windll.kernel32
        k.GlobalAlloc.restype = k.GlobalLock.restype = ctypes.c_void_p
        k.GlobalLock.argtypes = k.GlobalUnlock.argtypes = (ctypes.c_void_p,)
        drop = k.GlobalAlloc(0x2042, 20 + len(names))
        ctypes.memmove(k.GlobalLock(drop), (20).to_bytes(4, "little") + bytes(12) + (1).to_bytes(4, "little") + names, 20 + len(names))
        k.GlobalUnlock(drop)
        u.PostMessageW(video, 0x233, drop, 0)
        await until(lambda: big.name in pc.uploads, "file thả vào")
        assert pc.uploads[big.name] == big.read_bytes() and "log.txt" in pc.uploads and len(pc.uploads) == 2
        await pc.socks[-1].send_str(json.dumps({"t": "file", "id": "ma-file", "name": "../bao cao.txt", "size": 1800000}))
        got = tmp / "File nhận được" / "bao cao.txt"
        await until(got.exists, "file PC kia gửi")
        assert got.read_bytes() == b"noi dung " * 200000 and not list(got.parent.glob("*.part"))
        await until(lambda: "Đã nhận bao cao.txt" in app.info(), "báo đã nhận")
        print("file: gửi và nhận đúng từng byte")

        # tay cầm cắm vào máy này (chạy thử đọc từ pad.bin): đúng từng nút và cần; rút ra thì nhả hết
        pad = lambda: [m for m in pc.msgs if m["t"] == "pad"]
        (tmp / "pad.bin").write_bytes(struct.pack("<HBB4h", 0x1001, 255, 7, -32768, 123, 0, 32767))
        await until(pad, "tay cầm")
        (tmp / "pad.bin").write_bytes(b"")
        await until(lambda: len(pad()) > 1, "nhả tay cầm")
        assert pad() == [{"t": "pad", "b": 4097, "lt": 255, "rt": 7, "lx": -32768, "ly": 123, "rx": 0, "ry": 32767},
                         dict.fromkeys(("b", "lt", "rt", "lx", "ly", "rx", "ry"), 0) | {"t": "pad"}], pad()
        print("tay cầm: đúng")

        # rớt mạng thì tự nối lại bằng khoá thiết bị; PC kia ngắt thì dừng và báo
        n = len(pc.auth)
        udp = pc.udp = (await asyncio.get_running_loop().create_datagram_endpoint(UdpPC, local_addr=("127.0.0.1", pc.port)))[1]
        await pc.socks[-1].close()
        await until(lambda: not app.video(), "báo mất kết nối")
        video = await until(app.video, "tự nối lại")
        assert len(pc.auth) == n + 1 and pc.auth[-1]["token"] == "t" * 64 and "pass" not in pc.auth[-1]

        # hình qua UDP: hiện đúng dù mất 20% gói; khung TCP cũ tới trễ thì bỏ; mất trọn khung thì xin khung khoá; UDP đứt thì về TCP
        def corner():  # màu ở góc vốn là đỏ
            (w, h), img = size(video), shot(video)
            x, y = corner_xy(w, h, 1, "R")
            return min(COLORS, key=lambda c: abs(img[int(y), int(x)] - COLORS[c]).max())

        app.cmd(app.view(), ID_VQUAL)  # bảng Chất lượng ghi hình đang đi đường nào
        red, yellow = pc.frame, h264_frame("YBGR")
        await until(lambda: udp.peer, "cửa sổ trả đúng thử thách UDP")
        pc.frame = yellow
        await until(lambda: corner() == "Y", "hình qua UDP")
        while pc.hold is False or time.time() - udp.sent > 0.15:  # im quá 300 ms thì cửa sổ nhận khung TCP là đúng: máy bận thì làm lại
            pc.hold = False
            await asyncio.sleep(0.2)
            pc.hold = True
            await asyncio.sleep(0.06)
        await pc.socks[-1].send_bytes(red)
        await asyncio.sleep(0.1)
        assert corner() == "Y", "khung TCP tới trễ không được đè lên hình UDP"
        pc.hold, pc.frame = False, red + b"\0\0\0\1\x0c" + b"\xff" * 300000 + b"\x80"  # khung lớn 2 khối (đệm bằng NAL rỗng)
        await until(lambda: corner() == "R", "khung khoá lớn qua UDP")
        await until(lambda: udp.stats[3] > 10 and "qua UDP" in app.info(), "báo cáo và nhãn UDP")
        assert udp.stats[1] > 40 and udp.stats[2] == 0, f"mất gói trong mức dư thì không được mất khung: {udp.stats}"
        pc.take()
        udp.skip = 1
        await until(lambda: any(m["t"] == "key" for m in pc.msgs), "xin khung khoá khi mất trọn khung")
        await until(lambda: udp.stats[2] == 1, "báo mất đúng một khung")
        udp.on, pc.frame = False, yellow
        await until(lambda: corner() == "Y", "quay về TCP")
        await until(lambda: "qua TCP" in app.info(), "nhãn khi về TCP")
        pc.frame, pc.udp = red, None
        await until(lambda: corner() == "R", "hình qua TCP")
        print(f"đường UDP: {udp.stats[0]} mảnh, dựng lại {udp.stats[1]} mảnh bị mất, về TCP đúng")
        ini = (tmp / "remote_settings.ini").read_text("utf-8", "replace")
        assert "name=PC-THU" in ini and "rot=1" in ini and "ttttt" not in ini and "matkhau12" not in ini, ini
        await pc.socks[-1].close(code=4001)
        await until(lambda: not app.video(), "dừng khi PC kia ngắt")
        await asyncio.sleep(2.5)
        assert len(pc.auth) == n + 1 and app.view(), "PC kia đã ngắt thì không tự nối lại"
        save("view_kicked", app.view())
        app.cmd(app.view(), ID_VCLOSE)
        await until(lambda: not app.view(), "đóng cửa sổ")
        await asyncio.sleep(1.2)
        save("pc_saved", app.main)
        app.cmd(app.main, ID_PCGO)  # lần sau: bấm Kết nối là vào thẳng, vẫn xoay như cũ
        video = await until(app.video, "vào thẳng bằng khoá đã lưu")
        await until(lambda: corner() == "R", "nhớ góc xoay")
        assert not app.dialog(), "không được hỏi lại mật khẩu"
        print("tự nối lại, nhớ máy, nhớ góc xoay, không lưu mật khẩu: đúng")


async def main(shots=None):
    await asyncio.gather(look(shots), link(shots))
    print("pc_view_test OK")


if __name__ == "__main__":
    if sys.argv[1:2] != ["--here"]:
        sys.exit(hidden(__file__, *sys.argv[1:]))
    sys.stdout.reconfigure(encoding="utf-8")
    asyncio.run(asyncio.wait_for(main(sys.argv[3] if sys.argv[2:3] == ["--shots"] else None), 75))
