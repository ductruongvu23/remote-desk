"""Thử remote_desktop.html trong Chrome/Edge chạy ẩn với một PC giả (HTTPS + WebSocket + hình H.264 thật).

Không gửi chuột phím vào máy đang chạy: PC giả chỉ ghi lại tin nhắn trang gửi đi. Trên Windows, Chrome chạy ở một desktop riêng, ẩn.
Chạy: python tests/web_client_test.py      Cần: aiohttp, cryptography, av, numpy, pillow
"""
import asyncio, base64, contextlib, datetime, functools, io, ipaddress, json, os, pathlib, shutil, ssl, struct, subprocess, sys, tempfile, time

import aiohttp, av, numpy as np
from aiohttp import web
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parent.parent
W, H = 640, 360
COLORS = {"R": (255, 0, 0), "G": (0, 255, 0), "B": (0, 0, 255), "Y": (255, 255, 0)}  # góc: đỏ trên trái, lục trên phải...
CORNERS = {0: "RGBY", 1: "BRYG", 2: "YBGR", 3: "GYRB"}  # 4 góc nhìn thấy (trên trái, trên phải, dưới trái, dưới phải) khi xoay


def tone(k):
    """Gói âm thứ k: 10 ms, 48 kHz 2 kênh 16 bit; trái là số đếm, phải là số đếm đảo dấu, để so được từng mẫu."""
    n = np.arange(k * 480, (k + 1) * 480) % 30000
    return b"\x04" + np.stack([n, -n], 1).astype("<i2").tobytes()


def h264_frame(order="RGBY", picture=None):
    """Một khung hình của PC giả: bốn góc bốn màu theo order, hoặc một ảnh (picture) cho cảnh chụp giới thiệu."""
    img = np.full((H, W, 3), 128, np.uint8) if picture is None else np.array(picture.convert("RGB").resize((W, H)))
    for c, (y, x) in zip("" if picture else order, ((0, 0), (0, 1), (1, 0), (1, 1))):
        img[y * (H - 90) : y * (H - 90) + 90, x * (W - 160) : x * (W - 160) + 160] = COLORS[c]
    enc = av.CodecContext.create("libx264", "w")
    enc.width, enc.height, enc.pix_fmt, enc.framerate = W, H, "yuv420p", 30
    enc.options = {"preset": "ultrafast", "tune": "zerolatency", "x264-params": "keyint=1:colormatrix=bt709"}
    out = enc.encode(av.VideoFrame.from_ndarray(img, "rgb24").reformat(format="yuv420p", dst_colorspace=1)) + enc.encode(None)
    return b"\x01" + bytes(out[0])  # byte cờ: khung khoá, H.264


class FakePC:
    def __init__(self, name="PC-THU"):
        self.name, self.gap = name, 0.05  # gap: giây giữa hai khung hình
        self.dark = None  # PC nói vì sao chưa có hình (đang khoá màn hình...)
        self.msgs, self.auth, self.disps, self.socks, self.uploads = [], [], [0, 2], [], {}
        self.wall, self.asked = io.BytesIO(), 0  # hình nền một màu; số lần được hỏi
        Image.new("RGB", (1280, 720), (40, 160, 90)).save(self.wall, "JPEG", quality=95)
        self.udp, self.hold = None, False  # đường hình UDP (UdpPC); hold: tạm không gửi hình

    async def start(self, tmp):
        key = ec.generate_private_key(ec.SECP256R1())
        name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, "RemoteDesk Test")])
        now = datetime.datetime.now(datetime.timezone.utc)
        crt = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key()).serial_number(1)
               .not_valid_before(now - datetime.timedelta(1)).not_valid_after(now + datetime.timedelta(9))
               .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address(i)) for i in  # như PC thật: cả dải /24
                                                           ("127.0.0.1", *ipaddress.ip_network("192.168.0.0/24").hosts())]), False)
               .sign(key, hashes.SHA256()))
        pem = tmp / "cert.pem"
        pem.write_bytes(crt.public_bytes(serialization.Encoding.PEM) + key.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(pem)
        self.frame = h264_frame()
        app = web.Application(client_max_size=64 << 20)
        app.router.add_get("/", lambda r: web.Response(text=(ROOT / "remote_desktop.html").read_text("utf-8"), content_type="text/html"))
        app.router.add_get("/ws", self.ws)
        app.router.add_post("/upload", self.upload)
        app.router.add_get("/file", self.file)
        app.router.add_get("/art", self.art)
        self.runner = web.AppRunner(app, shutdown_timeout=0.1)
        await self.runner.setup()
        site = web.TCPSite(self.runner, "127.0.0.1", 0, ssl_context=ctx)
        await site.start()
        self.port = site._server.sockets[0].getsockname()[1]

    async def upload(self, req):
        assert req.headers["X-Token"] == "t" * 64
        self.uploads[req.query["name"]] = await req.read()
        return web.json_response({"ok": True})

    async def file(self, req):
        ok = req.headers["X-Token"] == "t" * 64 and req.query["id"] == "ma-file"
        return web.Response(body=b"noi dung " * 200000) if ok else web.Response(status=404)

    async def art(self, req):
        assert req.headers["X-Token"] == "t" * 64
        self.asked += 1
        return web.Response(body=self.wall.getvalue(), content_type="image/jpeg") if req.query["id"] == "wall" else web.Response(status=404)

    async def ws(self, req):
        s = web.WebSocketResponse()
        await s.prepare(req)
        a = json.loads((await s.receive()).data)
        self.auth.append(a)
        if a.get("token") != "t" * 64 and a.get("pair") != "ma-ghep" and (a.get("user"), a.get("pass")) != ("demo", "matkhau12"):
            await s.send_str('{"t":"badlogin"}')
            await s.close()
            return s
        hello = {"t": "hello", "name": self.name, "addrs": ["10.9.9.9:8443"], "token": "t" * 64, "keymap": None}
        if a.get("udp") and self.udp:
            hello["udp"] = {"key": base64.b64encode(self.udp.key).decode(), "sid": self.udp.sid}
        await s.send_str(json.dumps(hello))

        async def video():
            k = 0
            while not s.closed:
                if not self.hold and not (self.udp and self.udp.send(self.frame)):
                    await s.send_bytes(self.frame)
                for _ in range(5 if a.get("audio") else 0):  # 50 ms hình đi kèm 50 ms tiếng
                    await s.send_bytes(tone(k))
                    k += 1
                await asyncio.sleep(self.gap)

        self.socks.append(s)  # cho bộ thử tự ngắt từ phía PC
        task = asyncio.create_task(video())
        async for m in s:
            m = json.loads(m.data)
            if m["t"] == "ping":
                await s.send_str(json.dumps({"t": "pong", "c": m["c"], "enc": "Giả", "size": [W, H], "q": [1600, 60, 20, 1], "disp": self.disps}
                                            | ({"dark": self.dark} if self.dark else {})))
            else:
                self.msgs.append(m)
        task.cancel()
        return s

    def take(self):
        m, self.msgs = self.msgs, []
        return m


EXP = [1]
for _ in range(509):
    EXP.append(EXP[-1] << 1 ^ (0x11D if EXP[-1] & 0x80 else 0))
LOG = {x: i for i, x in enumerate(EXP[:255])}
MUL = np.array([[EXP[LOG[a] + LOG[b]] if a and b else 0 for b in range(256)] for a in range(256)], np.uint8)


@functools.cache
def shards(frame):
    """Khung -> các khối (mảnh dữ liệu + mảnh dư, số mảnh dư): 1200 byte một mảnh, tối đa 200 mảnh một khối, dư 20%."""
    out, blocks = [], [frame[i : i + 240000] for i in range(0, len(frame), 240000)]
    for b, data in enumerate(blocks):
        k = -(-len(data) // 1200)
        m = max(1, -(-k // 5))
        d = np.frombuffer(data.ljust(k * 1200, b"\0"), np.uint8).reshape(k, 1200)
        par = [np.bitwise_xor.reduce([MUL[EXP[255 - LOG[(k + i) ^ j]]][d[j]] for j in range(k)]) for i in range(m)]
        out.append(([struct.pack(">I5Bx", len(frame), b, len(blocks), i, k, m) + s.tobytes() for i, s in enumerate([*d, *par])], m))
    return out


class UdpPC(asyncio.DatagramProtocol):
    """Phía gửi của đường hình UDP, viết lại từ phần mô tả giao thức chứ không dùng chung mã với remote_host.cpp, để hai bên kiểm chéo.

    Mạng giả rất xấu: mỗi khối mất đúng bằng số mảnh dư, gói tới lộn xộn, trùng lặp, chen gói bị sửa. Cửa sổ vẫn phải hiện đủ hình."""

    def __init__(self):
        self.key, self.sid, self.chal = os.urandom(32), 0x9ABCDEF0, int.from_bytes(os.urandom(8), "big")
        self.gcm, self.rng = AESGCM(self.key), np.random.default_rng(1)
        self.seq = self.up = self.no = self.skip = 0  # skip: số khung sắp tới mất trọn
        self.peer, self.stats, self.on = None, [0] * 4, True  # stats: mảnh nhận, mảnh dựng lại, khung mất, khung vừa giao
        self.sent = 0  # lúc gửi khung gần nhất

    def connection_made(self, tr):
        self.tr = tr

    def put(self, kind, body, to):
        self.seq += 1
        head = struct.pack(">BxIQ", kind, self.sid, self.seq)
        p = head + self.gcm.encrypt(struct.pack(">IQ", 1, self.seq), body, head)
        self.tr.sendto(p, to)
        return p

    def datagram_received(self, p, addr):
        kind, sid, seq = struct.unpack(">BxIQ", p[:14])
        chal, *stats = struct.unpack(">Q4I", self.gcm.decrypt(struct.pack(">IQ", 2, seq), p[14:], p[:14]))
        assert sid == self.sid and seq > self.up and kind == (4 if chal else 1), (kind, sid, seq)
        self.up = seq
        if chal == self.chal:
            self.peer, self.stats = addr, stats
        else:
            self.put(2, struct.pack(">Q", self.chal), addr)

    def send(self, frame):
        if not self.peer or not self.on:
            return False
        self.no, self.sent = self.no + 1, time.time()
        if self.skip:
            self.skip -= 1
            return True
        for block, m in shards(frame):
            for i in self.rng.permutation(len(block))[m:]:
                p = self.put(3, struct.pack(">I", self.no) + block[i], self.peer)
                if i % 5 == 0:
                    self.tr.sendto(p, self.peer)
                if i % 7 == 0:
                    self.tr.sendto(p[:-1] + bytes([p[-1] ^ 1]), self.peer)
        return True


class Page:
    """Một tab Chrome chạy ẩn, điều khiển qua DevTools."""

    def __init__(self, http, ws):
        self.http, self.ws, self.n = http, ws, 0

    async def cmd(self, method, **params):
        self.n += 1
        await self.ws.send_json({"id": self.n, "method": method, "params": params})
        async for m in self.ws:
            m = m.json()
            if m.get("id") == self.n:
                assert "error" not in m, (method, m["error"])
                return m["result"]

    async def js(self, code):
        r = await self.cmd("Runtime.evaluate", expression=code, awaitPromise=True, returnByValue=True)
        assert "exceptionDetails" not in r, (code, r["exceptionDetails"])
        return r["result"].get("value")

    async def until(self, code, what, secs=10):
        for _ in range(int(secs * 20)):
            if await self.js(code):
                return
            await asyncio.sleep(0.05)
        raise AssertionError("chờ mãi không thấy: " + what)

    async def shot(self):
        return np.array(Image.open(io.BytesIO(base64.b64decode((await self.cmd("Page.captureScreenshot"))["data"]))).convert("RGB")).astype(int)

    async def touch(self, *points):
        """points: các chỗ ngón tay đi qua, rồi nhấc lên."""
        for i, (x, y) in enumerate(points):
            await self.cmd("Input.dispatchTouchEvent", type="touchMove" if i else "touchStart", touchPoints=[{"x": x, "y": y}])
        await self.cmd("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])

    async def click(self, sel):
        await self.press(*await self.js(f"(()=>{{const r=document.querySelector('{sel}').getBoundingClientRect();return [r.x+r.width/2,r.y+r.height/2]}})()"))

    async def press(self, x, y):
        for t in ("mousePressed", "mouseReleased"):
            await self.cmd("Input.dispatchMouseEvent", type=t, x=x, y=y, button="left", clickCount=1)


def shown(vw, vh, rot):
    """Khung hình nhìn thấy trên màn vw×vh (giữ tỉ lệ): trái, trên, rộng, cao."""
    w, h = (H, W) if rot % 2 else (W, H)
    s = min(vw / w, vh / h)
    return (vw - w * s) / 2, (vh - h * s) / 2, w * s, h * s


def corner_xy(vw, vh, rot, letter):
    x0, y0, w, h = shown(vw, vh, rot)
    i = CORNERS[rot].index(letter)
    return x0 + w * (0.05 if i % 2 == 0 else 0.95), y0 + h * (0.05 if i < 2 else 0.95)


async def check_rotation(p, vw, vh, rotate, what):
    """Xoay đủ một vòng: 4 góc hình phải đúng màu, hình phải đầy màn theo chiều mới."""
    for rot in (0, 1, 2, 3, 0):
        await p.js("$('#bar').style.visibility = 'hidden'")  # thanh công cụ mờ đè lên góc hình
        img = await p.shot()
        await p.js("$('#bar').style.visibility = ''")
        for c in "RGBY":
            x, y = corner_xy(vw, vh, rot, c)
            got = img[int(y), int(x)]
            assert abs(got - COLORS[c]).max() < 60, f"{what}: xoay {rot * 90} độ, góc {c} ở ({x:.0f},{y:.0f}) ra màu {got}"
        await rotate()
    await p.js("setRot(0)")


def hidden(file, *args):
    """Chạy lại file trên một desktop Windows riêng, ẩn; trả về mã thoát. Cửa sổ thử không hiện, không giành focus; trang khoá bàn phím
    (keyboard.lock) thì Chrome chỉ bắt phím ở desktop đó, không nuốt phím Alt, Ctrl, Win của người đang dùng máy.
    subprocess không cho chọn desktop nên gọi thẳng CreateProcessW."""
    import ctypes, ctypes.wintypes as wt, msvcrt

    u, k = ctypes.WinDLL("user32", use_last_error=True), ctypes.WinDLL("kernel32", use_last_error=True)
    u.CreateDesktopW.restype = wt.HANDLE
    k.WaitForSingleObject.argtypes, k.GetExitCodeProcess.argtypes = [wt.HANDLE, wt.DWORD], [wt.HANDLE, ctypes.POINTER(wt.DWORD)]
    name = f"rdtest{os.getpid()}"
    assert u.CreateDesktopW(name, None, None, 0, 0x10000000, None), ctypes.WinError(ctypes.get_last_error())  # GENERIC_ALL; tự mất khi hết tiến trình dùng
    out = [msvcrt.get_osfhandle(f) for f in (1, 2)]
    for h in out:
        os.set_handle_inheritable(h, True)
    desk = ctypes.create_unicode_buffer("winsta0\\" + name)
    si = struct.pack("I4xQQQ8I2H4xQQQQ", 104, 0, ctypes.addressof(desk), 0, *[0] * 7, 0x100, 0, 0, 0, 0, *out)  # STARTUPINFOW, STARTF_USESTDHANDLES
    pi, code = (wt.HANDLE * 3)(), wt.DWORD(1)
    cmd = ctypes.create_unicode_buffer(subprocess.list2cmdline([sys.executable, file, "--here", *args]))
    assert k.CreateProcessW(None, cmd, None, None, True, 0, None, None, si, pi), ctypes.WinError(ctypes.get_last_error())
    k.WaitForSingleObject(pi[0], 90000), k.GetExitCodeProcess(pi[0], ctypes.byref(code))
    return code.value


async def main():
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="rdweb"))
    pc = FakePC()
    await pc.start(tmp)
    exe = next(filter(None, map(shutil.which, ("google-chrome", "chromium", "msedge"))), None) or next(
        p for p in ("C:/Program Files/Google/Chrome/Application/chrome.exe", "C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe")
        if pathlib.Path(p).exists())
    # do-not-de-elevate: mở từ cửa sổ quản trị thì Chrome không tự chạy lại qua Explorer, tức là không nhảy về desktop thật
    chrome = subprocess.Popen([exe, "--headless=new", "--do-not-de-elevate", "--remote-debugging-port=0", f"--user-data-dir={tmp / 'profile'}", "--no-first-run",
                               "--mute-audio", "--ignore-certificate-errors", "--window-size=1280,800", "about:blank"], stderr=subprocess.DEVNULL)
    try:
        port_file = tmp / "profile" / "DevToolsActivePort"
        while not port_file.exists() or not port_file.read_text():
            await asyncio.sleep(0.05)
        port = port_file.read_text().split()[0]
        async with aiohttp.ClientSession() as http:

            async def tab(mobile=None):
                t = await (await http.put(f"http://127.0.0.1:{port}/json/new?about:blank")).json()
                p = Page(http, await http.ws_connect(t["webSocketDebuggerUrl"], max_msg_size=0))
                if mobile:
                    await p.cmd("Emulation.setDeviceMetricsOverride", width=mobile[0], height=mobile[1], deviceScaleFactor=1, mobile=True)
                    await p.cmd("Emulation.setTouchEmulationEnabled", enabled=True, maxTouchPoints=5)
                else:
                    await p.cmd("Emulation.setDeviceMetricsOverride", width=1280, height=720, deviceScaleFactor=1, mobile=False)
                await p.cmd("Page.enable")
                await p.cmd("Page.bringToFront")  # tab phía sau không được toàn màn hình, khoá chuột
                await p.cmd("Page.navigate", url=f"https://127.0.0.1:{pc.port}/")
                await p.until("document.readyState==='complete' && typeof connect==='function'", "trang tải xong")
                return p

            # --- máy tính điều khiển máy tính ---
            p = await tab()
            await p.until("!!document.querySelector('#lu')", "ô đăng nhập")
            await p.js("$('#lu').value='demo'; $('#lp').value='sai'; login()")
            await p.until("$('#helpBody').textContent.includes('Sai tên')", "báo sai mật khẩu")
            await p.js("$('#lu').value='demo'; $('#lp').value='matkhau12'; login()")
            await p.until(f"cv.width==={W} && cv.height==={H} && frames>0 && q", "hình đầu tiên")
            assert await p.js("store.get('token')") == "t" * 64 and await p.js("matchMedia('(hover: hover) and (pointer: fine)').matches")
            assert not await p.js("$('#bRot').hidden") and await p.js("$('#bKbd').hidden && keysEl.hidden")
            await check_rotation(p, 1280, 720, lambda: p.click("#bRot"), "máy tính")
            print("máy tính: nút Xoay đúng cả 4 chiều")

            # tiếng: chỉ phát sau lần bấm đầu tiên; các gói nối đuôi nhau, đúng từng mẫu
            assert pc.auth[-1]["audio"] is True and await p.js("!actx || actx.state==='running'")
            await p.js("""window.S=[]; const st=AudioBufferSourceNode.prototype.start;
                AudioBufferSourceNode.prototype.start=function(t){S.push([t,this.buffer.length,this.buffer.getChannelData(0)[0]*32768,this.buffer.getChannelData(1)[479]*32768]);return st.call(this,t)}""")
            await p.click("#bRot")
            await p.until("S.length>60", "tiếng phát ra")
            got = await p.js("setRot(0), S")
            assert all(y[3] == -((y[2] + 479) % 30000) for y in got), "sai mẫu trong gói"
            smooth = [abs(y[0] - x[0] - 0.01) < 1e-6 and y[2] == (x[2] + 480) % 30000 for x, y in zip(got, got[1:])]
            assert sum(smooth) > 0.8 * len(smooth), f"tiếng bị ngắt quãng: {sum(smooth)}/{len(smooth)}"  # máy bận thì được bỏ vài gói
            print("máy tính: tiếng nối liền, đúng từng mẫu")

            # chất lượng: hiện đúng giá trị lẻ PC đang dùng, đổi là gửi ngay
            pc.take()
            await p.click("#bSet")
            rows = "Object.fromEntries([...document.querySelectorAll('#panel fieldset')].map(f=>[f.firstChild.textContent,f.querySelector(':checked')?.value??null]))"
            got = await p.js(rows)
            hevc = {"Mã hoá": "1"} if await p.js("hevcOK") else {}
            assert got == {"Độ phân giải: 1600 px": None, "Khung hình mỗi giây": "60", "Bitrate, Mbps": "20", **hevc, "Màn hình": "0", "Tiếng của PC": "1"}, got
            for name, value in (("w", 1920), ("fps", 120), ("disp", 1), ("sound", 0)):
                await p.click(f'#panel [name={name}][value="{value}"]')
            await asyncio.sleep(0.2)
            assert (got := pc.take()) == [{"t": "quality", "w": 1920}, {"t": "quality", "fps": 120}, {"t": "quality", "disp": 1}, {"t": "audio", "on": 0}], got
            assert "Độ phân giải" in (got := await p.js(rows)) and got["Tiếng của PC"] == "0" and await p.js("!sound && store.get('sound')==='0'"), got
            for how, shut in {"bấm lại nút": lambda: p.click("#bSet"), "bấm ra ngoài": lambda: p.press(60, 600),
                              "phím Esc": lambda: p.cmd("Input.dispatchKeyEvent", type="rawKeyDown", code="Escape", key="Escape")}.items():
                assert await p.js("!$('#sheet').hidden")
                await shut()
                assert await p.js("$('#sheet').hidden && $('#bSet').ariaExpanded==='false'"), f"bảng Chất lượng không đóng: {how}"
                await p.click("#bSet")
            await p.press(60, 600)
            assert pc.take() == [] and await p.js("!document.pointerLockElement"), "cú bấm đóng bảng không được lọt sang PC kia"
            print("máy tính: đổi chất lượng và màn hình đúng")
            pc.hold, pc.dark = True, "PC đang khoá <b>thử</b>"
            await p.until("$('#help').style.display==='flex' && $('#why').textContent.includes('khoá <b>thử')", "nói vì sao chưa có hình")
            pc.hold, pc.dark = False, None
            await p.until("$('#help').style.display==='none'", "hình hiện lại khi PC mở khoá")
            print("máy tính: PC khoá màn hình thì nói lý do")

            # khoá chuột: di chuyển theo hướng nhìn thấy, phím tắt xoay không lọt sang PC kia, nhả chuột thì nhả phím
            await p.cmd("Input.dispatchMouseEvent", type="mouseMoved", x=600, y=400)
            for t in ("mousePressed", "mouseReleased"):
                await p.cmd("Input.dispatchMouseEvent", type=t, x=600, y=400, button="left", clickCount=1)
            await p.until("document.pointerLockElement===touch", "khoá chuột")
            await p.until("getComputedStyle($('#bar')).display==='none'", "thanh công cụ ẩn khi đang điều khiển")
            await asyncio.sleep(0.2)
            pc.take()
            for rot, want in enumerate([(30, 10), (10, -30), (-30, -10), (-10, 30)]):
                await p.js("touch.dispatchEvent(new MouseEvent('mousemove',{movementX:30,movementY:10}))")
                await asyncio.sleep(0.1)
                got = pc.take()
                assert got == [{"t": "r", "dx": want[0], "dy": want[1]}], (rot, got)
                for t in ("rawKeyDown", "keyUp"):
                    await p.cmd("Input.dispatchKeyEvent", type=t, code="KeyR", key="R", windowsVirtualKeyCode=82, modifiers=11)
                await asyncio.sleep(0.1)
                assert await p.js("rot") == (rot + 1) % 4 and pc.take() == [], "phím tắt xoay"
            # chép dán: chữ chép ở PC kia vào clipboard máy này; Ctrl+V thì chữ sang trước, phím dán sang sau, dán lại lần nữa không gửi chữ lại
            await p.cmd("Browser.grantPermissions", permissions=["clipboardReadWrite", "clipboardSanitizedWrite"])
            await pc.socks[-1].send_str(json.dumps({"t": "clip", "s": "từ PC kia"}))
            await asyncio.sleep(0.2)
            assert await p.js("navigator.clipboard.readText()") == "từ PC kia" and pc.auth[-1]["clip"] is True
            await p.js("navigator.clipboard.writeText('dán\\nthử')")
            for again in (False, True):
                await p.cmd("Input.dispatchKeyEvent", type="rawKeyDown", code="ControlLeft", key="Control", windowsVirtualKeyCode=17, modifiers=2)
                await p.cmd("Input.dispatchKeyEvent", type="rawKeyDown", code="KeyV", key="v", windowsVirtualKeyCode=86, modifiers=2, commands=["paste"])
                await p.cmd("Input.dispatchKeyEvent", type="keyUp", code="KeyV", key="v", windowsVirtualKeyCode=86, modifiers=2)
                await p.cmd("Input.dispatchKeyEvent", type="keyUp", code="ControlLeft", key="Control", windowsVirtualKeyCode=17)
                await asyncio.sleep(0.15)
                got = [(m["t"], m["s"].replace("\r", "") if "s" in m else (m["keys"], m["d"])) for m in pc.take()]
                keys = [("k", ("LCTRL", 1)), ("k", ("V", 1)), ("k", ("V", 0)), ("k", ("LCTRL", 0))]
                assert got == (keys if again else keys[:1] + [("clip", "dán\nthử")] + keys[1:]), got
            print("máy tính: chép dán hai chiều đúng thứ tự")
            await p.cmd("Input.dispatchKeyEvent", type="rawKeyDown", code="KeyW", key="w", windowsVirtualKeyCode=87)
            await p.js("document.exitPointerLock()")
            await p.until("!document.pointerLockElement && !$('#bar').hidden", "nhả chuột")
            await asyncio.sleep(0.2)
            assert pc.take() == [{"t": "k", "keys": "W", "d": 1}, {"t": "k", "keys": "W", "d": 0}]
            print("máy tính: chuột, phím tắt và nhả phím đúng khi xoay")

            # nhớ góc xoay, vào lại bằng khoá thiết bị, ngắt thì không tự nối lại
            await p.js("setRot(3)")
            await p.cmd("Page.reload")
            await asyncio.sleep(0.3)
            await p.until("typeof rot==='number' && rot===3 && frames>0", "nhớ góc xoay sau khi tải lại")
            assert pc.auth[-1].get("token") == "t" * 64 and "pass" not in pc.auth[-1]
            n = len(pc.auth)
            await p.click("#bBye")
            await asyncio.sleep(1.5)
            assert len(pc.auth) == n and "Đã ngắt" in await p.js("$('#helpBody').textContent")
            print("máy tính: nhớ góc xoay, nút Ngắt đúng")

            # --- điện thoại cầm dọc ---
            vw, vh = 390, 844
            p = await tab((vw, vh))
            await p.until(f"cv.width==={W} && frames>0", "hình trên điện thoại")
            bar = await p.js("(()=>{const r=$('#bar').getBoundingClientRect();return [r.left,r.right]})()")
            assert bar[0] >= 0 and bar[1] <= vw, f"thanh công cụ tràn màn điện thoại: {bar}"
            await p.until("keysEl.children.length>10", "nút keymap")
            keys = await p.js("[...keysEl.children].map(k=>{const r=k.getBoundingClientRect();return [k.textContent,r.left,r.top,r.right,r.bottom]})")
            assert all(k[1] >= 0 and k[3] <= vw for k in keys), f"nút keymap lòi khỏi màn điện thoại: {keys}"
            hit = [(a[0], b[0]) for i, a in enumerate(keys) for b in keys[:i] if a[1] < b[3] and b[1] < a[3] and a[2] < b[4] and b[2] < a[4]]
            assert not hit, f"nút keymap đè nhau: {hit}"
            await p.js("keysEl.hidden=true; setRot(0); setMode('direct')")
            await check_rotation(p, vw, vh, lambda: p.js("$('#bRot').click()"), "điện thoại")
            for rot in range(4):
                await p.js(f"setRot({rot})")
                for c, (x, y) in {"R": (0, 0), "G": (1, 0), "B": (0, 1), "Y": (1, 1)}.items():
                    pc.take()
                    await p.touch(corner_xy(vw, vh, rot, c))
                    await asyncio.sleep(0.05)
                    m = pc.take()
                    assert [k["t"] for k in m] == ["m", "k", "k"], m
                    assert abs(m[0]["x"] - x) < 0.07 and abs(m[0]["y"] - y) < 0.07, f"chạm góc {c} khi xoay {rot * 90} độ ra {m[0]}"
            await p.js("setMode('trackpad')")
            for rot, want in enumerate([(1, 0), (0, -1), (-1, 0), (0, 1)]):  # vuốt sang phải trên màn
                await p.js(f"setRot({rot})")
                pc.take()
                await p.touch((150, 400), (170, 400), (200, 400))
                await asyncio.sleep(0.05)
                m = [k for k in pc.take() if k["t"] == "r"]
                dx, dy = sum(k["dx"] for k in m), sum(k["dy"] for k in m)
                assert abs(dx - want[0] * 110) < 1 and abs(dy - want[1] * 110) < 1, (rot, dx, dy)
            print("điện thoại: chạm và trackpad đúng khi xoay")
    finally:
        # đóng qua DevTools: terminate() có thể chỉ tắt tiến trình đầu, để sót các tiến trình con
        with contextlib.suppress(Exception):
            async with aiohttp.ClientSession() as http:
                v = await (await http.get(f"http://127.0.0.1:{port}/json/version")).json()
                await Page(http, await http.ws_connect(v["webSocketDebuggerUrl"])).cmd("Browser.close")
        chrome.terminate()
        await pc.runner.cleanup()
        for _ in range(100):  # còn tiến trình Chrome nào thì hồ sơ còn bị giữ, không xoá được
            shutil.rmtree(tmp, ignore_errors=True)
            if not tmp.exists():
                break
            await asyncio.sleep(0.1)
        else:
            raise AssertionError(f"Chrome của bài thử chưa thoát, còn giữ {tmp}")
    print("web_client_test OK")


if __name__ == "__main__":
    if os.name == "nt" and sys.argv[1:2] != ["--here"]:
        sys.exit(hidden(__file__, *sys.argv[1:]))
    sys.stdout.reconfigure(encoding="utf-8")
    asyncio.run(asyncio.wait_for(main(), 60))
