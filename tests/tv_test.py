"""Thử app Android TV trên máy ảo (hoặc TV nối adb) với PC giả: đi bằng phím của remote như người dùng, đọc chữ đang hiện,
kiểm tin PC nhận được, chụp lại từng màn. CI chạy bài này trên máy ảo Android TV 1080p (.github/workflows/android.yml).

Chạy: python tests/tv_test.py <app-debug.apk> <thư mục để ảnh>      Cần: adb và các gói của web_client_test.py
XOÁ dữ liệu của app trên thiết bị đang nối (pm clear).
"""
import asyncio, hashlib, html, io, json, math, pathlib, re, ssl, subprocess, sys, tempfile, time

from aiohttp import web
from PIL import Image, ImageDraw

from web_client_test import COLORS, FakePC, h264_frame

PKG = "vn.vdt.remotedesk.tv"
PREFS = "shared_prefs/rd.xml"


def picture(w, h, sky, hills):
    w, h = w * 2, h * 2  # vẽ to gấp đôi rồi thu lại cho mịn
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(h):
        d.line([(0, y), (w, y)], tuple(int(a + (b - a) * y / h) for a, b in zip(*sky)))
    for i, c in enumerate(hills):
        top = h * (.5 + .16 * i)
        d.polygon([(0, h), *((x, top + h * .09 * math.sin(x / w * (5 + 2 * i) + 2 * i)) for x in range(0, w + 8, 8)), (w, h)], c)
    b = io.BytesIO()
    img.resize((w // 2, h // 2), Image.LANCZOS).save(b, "JPEG", quality=90)
    return b


COVERS = {"g1": ((120, 40, 30), (240, 150, 60)), "g2": ((20, 60, 110), (120, 200, 220))}


class GamePC(FakePC):
    def __init__(self, name, wall):
        super().__init__(name)
        self.wall = wall

    async def art(self, req):
        if (sky := COVERS.get(req.query["id"])):
            return web.Response(body=picture(300, 450, sky, [(30, 30, 40)]).getvalue(), content_type="image/jpeg")
        if self.wall:
            return await super().art(req)
        self.asked += 1
        return web.Response(status=404)  # PC chạy bản cũ, hoặc để nền một màu


class TV:
    def __init__(self, out):
        self.out, self.n = out, 0

    async def adb(self, *a, **k):
        r = await asyncio.to_thread(subprocess.run, ["adb", *a], capture_output=True, timeout=90, **k)
        assert r.returncode == 0, (a, r.stdout[-400:], r.stderr[-400:])
        return r.stdout

    async def key(self, *names):
        for n in names:
            await self.adb("shell", "input", "keyevent", "KEYCODE_" + n)
        await asyncio.sleep(.4)

    async def type(self, s, picture=None):
        """Gõ vào ô đang chọn. Bàn phím trên màn của TV tự mở khi có phím và giữ luôn các mũi tên: đóng nó lại rồi mới đi tiếp."""
        await self.adb("shell", "input", "text", s)
        await asyncio.sleep(2)
        if picture:
            await self.shot(picture)
        if b"mInputShown=true" in await self.adb("shell", "dumpsys", "input_method"):
            await self.key("BACK")
        await asyncio.sleep(.4)

    async def start(self, *extra):
        await self.adb("shell", "am", "force-stop", PKG)
        await self.adb("shell", "am", "start", "-W", "-n", f"{PKG}/.MainActivity", *extra)

    async def prefs(self, items):
        x = "".join(f'<long name="{k}" value="{v}" />' if isinstance(v, int) else f'<string name="{k}">{html.escape(v)}</string>' for k, v in items.items())
        f = pathlib.Path(self.out, "rd.xml")
        f.write_text(f"<?xml version='1.0' encoding='utf-8'?><map>{x}</map>", "utf-8")
        await self.adb("shell", "am", "force-stop", PKG)
        await self.adb("push", str(f), "/data/local/tmp/rd.xml")
        await self.adb("shell", f"run-as {PKG} sh -c 'mkdir -p shared_prefs && cp /data/local/tmp/rd.xml {PREFS}'")
        f.unlink()

    async def saved(self):
        x = (await self.adb("exec-out", "run-as", PKG, "cat", PREFS)).decode()
        return {k: html.unescape(v) for k, v in re.findall(r'<string name="([^"]+)">([^<]*)</string>', x)}

    async def see(self, *want, wait=20):
        """Chờ tới khi các chữ này cùng hiện trên màn."""
        end, now = time.monotonic() + wait, ""
        while time.monotonic() < end:
            x = (await self.adb("exec-out", "uiautomator", "dump", "/dev/tty")).decode("utf-8", "replace")
            now = "\n".join(html.unescape(t) for t in re.findall(r' text="([^"]+)"', x)) or now
            if all(w in now for w in want):
                return now
        raise AssertionError(f"chờ {want} mà màn chỉ có:\n{now}")

    async def shot(self, name):
        self.n += 1
        png = await self.adb("exec-out", "screencap", "-p")
        pathlib.Path(self.out, f"{self.n:02d}_{name}.png").write_bytes(png)
        return Image.open(io.BytesIO(png)).convert("RGB")


def wall_shown(img):
    """Hình nền của PC văn phòng (trời xanh) phủ kín màn."""
    r, g, b = img.getpixel((img.width - 60, img.height // 4))
    assert b > 90 and b > r, f"hình nền của PC phải phủ kín màn, góc phải là {(r, g, b)}"


async def until(what, f, wait=20):
    end = time.monotonic() + wait
    while not (r := f()):
        assert time.monotonic() < end, "chờ mãi không thấy: " + what
        await asyncio.sleep(.1)
    return r


async def main(apk, out):
    out.mkdir(parents=True, exist_ok=True)
    tv = TV(out)
    try:
        await steps(tv, apk)
    except BaseException:
        await tv.shot("loi")
        raise
    print("tv_test OK")


async def steps(tv, apk):
    office = GamePC("PC văn phòng", picture(1280, 800, ((60, 110, 190), (250, 190, 150)), [(70, 90, 140), (45, 60, 100), (20, 30, 55)]))
    plain = GamePC("MAY-CHOI-GAME", None)
    with tempfile.TemporaryDirectory() as tmp:
        await office.start(pathlib.Path(tmp))
        await plain.start(pathlib.Path(tmp))
    at, at2 = (f"10.0.2.2:{p.port}" for p in (office, plain))  # máy ảo thấy máy đang chạy nó ở 10.0.2.2
    sent = lambda p, t, **m: next((x for x in p.msgs if x["t"] == t and all(x.get(k) == v for k, v in m.items())), None)

    await tv.adb("install", "-r", "-g", str(apk))
    await tv.adb("shell", "pm", "clear", PKG)
    await tv.adb("shell", "settings", "put", "secure", "show_ime_with_hard_keyboard", "0")
    now = {"updAt": int(time.time() * 1000)}  # vừa kiểm cập nhật: không hỏi GitHub trong lúc thử
    await tv.prefs(now)

    # lần đầu mở: chưa có PC nào, thêm bằng địa chỉ
    await tv.start()
    await tv.see("Chưa có PC nào", "Mở Remote Desk trên PC cùng mạng", "Thêm PC", "Cài đặt", "Chưa có tay cầm")
    await tv.shot("chua_co_pc")
    await tv.key("DPAD_CENTER")
    await tv.see("Địa chỉ, ví dụ", "Tên đăng nhập", "Mật khẩu", "Vào máy")
    await tv.key("DPAD_DOWN", "DPAD_DOWN", "DPAD_DOWN", "DPAD_CENTER")
    await tv.see("Nhập địa chỉ của PC")  # để trống thì nói rõ thiếu gì
    await tv.shot("them_pc")
    await tv.key("DPAD_UP", "DPAD_UP", "DPAD_UP")
    for s, name in ((at, "ban_phim"), ("demo", None), ("matkhau12", None)):
        await tv.type(s, name)
        await tv.key("DPAD_DOWN")
    await tv.shot("da_dien")
    await tv.key("DPAD_CENTER")

    # vào PC: đăng nhập, hình, bàn phím
    a = await until("TV đăng nhập", lambda: office.auth and office.auth[0])
    assert (a["user"], a["pass"], a["fw"], a["fh"]) == ("demo", "matkhau12", 1920, 1080), a
    await until("chuột của TV được giữ", lambda: office.socks)
    for _ in range(40):  # hình thật giải mã xong: bốn góc đỏ, lục, lam, vàng
        img = await tv.shot("dieu_khien")
        w, h = img.size
        got = [img.getpixel(p) for p in ((60, 60), (w - 60, 60), (60, h - 60), (w - 60, h - 60))]
        if all(max(abs(x - y) for x, y in zip(g, COLORS[c])) < 50 for g, c in zip(got, "RGBY")):
            break
        tv.n -= 1
        await asyncio.sleep(.5)
    else:
        raise AssertionError(f"hình không đúng, bốn góc là {got}")
    await tv.key("W")
    await until("phím W", lambda: sent(office, "k", keys="W", d=1) and sent(office, "k", keys="W", d=0))

    # PC khoá màn hình: nói lý do thay cho hình đứng im, menu vẫn mở được
    await until("TV hỏi hình nền ngay trong phiên đầu", lambda: office.asked)
    office.hold, office.dark = True, "PC đang khoá hoặc Windows đang hỏi quyền quản trị. Mở khoá hay trả lời ngay trên PC, hình sẽ tự hiện lại."
    await tv.see("PC văn phòng", "PC đang khoá")
    wall_shown(await tv.shot("pc_khoa"))
    await tv.key("BACK")
    await asyncio.sleep(1)
    await tv.shot("pc_khoa_menu")
    await tv.key("BACK")
    await tv.see("PC đang khoá")
    office.hold, office.dark = False, None
    await asyncio.sleep(2)
    img = await tv.shot("mo_khoa")
    assert max(abs(x - y) for x, y in zip(img.getpixel((60, 60)), COLORS["R"])) < 50, f"mở khoá mà hình chưa hiện lại: {img.getpixel((60, 60))}"
    office.take()

    # menu trong phiên: game và chất lượng
    office.frame = h264_frame(picture=Image.open(office.wall))
    await tv.key("BACK")
    await until("hỏi danh sách game", lambda: sent(office, "games"))
    await office.socks[-1].send_str(json.dumps({"t": "games", "list": [
        {"id": "g1", "name": "Sa mạc đỏ", "art": True}, {"id": "g2", "name": "Biển sâu", "art": True}, {"id": "g3", "name": "Game chưa có ảnh bìa", "art": False}]}))
    await asyncio.sleep(2.5)
    await tv.shot("menu")
    await tv.key("DPAD_DOWN", *["DPAD_LEFT"] * 3, *["DPAD_RIGHT"] * 3)
    await tv.shot("menu_chat_luong")
    await tv.key("DPAD_CENTER")
    await until("đổi độ phân giải", lambda: sent(office, "quality", w=1920))  # PC giả báo 1600: mức kế tiếp là 1080p
    await tv.key("DPAD_UP", *["DPAD_LEFT"] * 3, "DPAD_RIGHT")
    await tv.shot("menu_game")
    await tv.key("DPAD_CENTER")
    await until("mở game", lambda: sent(office, "launch", id="g1"))
    office.take()
    await tv.key("A")  # menu đã đóng: phím lại sang PC
    await until("phím sau khi đóng menu", lambda: sent(office, "k", keys="A", d=1))
    await tv.key("BACK", "DPAD_DOWN", *["DPAD_LEFT"] * 3, "DPAD_CENTER")

    # ngắt rồi về màn đầu: PC đã lưu, hình nền lấy bằng khoá thiết bị
    await tv.see("PC văn phòng", "Đang bật. Bấm OK để vào.")
    await until("TV hỏi hình nền", lambda: office.asked)
    s = await tv.saved()
    assert s["hosts"] == at and s["tok:" + at] == "t" * 64 and len(s["pin:" + at]) == 64 and s["name:" + at] == "PC văn phòng", s

    # nhiều PC: có hình nền, không có hình nền, đang tắt
    pin2 = hashlib.sha256(ssl.PEM_cert_to_DER_cert(await asyncio.to_thread(ssl.get_server_certificate, ("127.0.0.1", plain.port)))).hexdigest()
    off = "10.0.2.2:9"
    await tv.prefs(now | s | {"hosts": f"{at}\n{at2}\n{off}", "tok:" + at2: "t" * 64, "pin:" + at2: pin2, "name:" + at2: "MAY-CHOI-GAME",
                              "tok:" + off: "t" * 64, "name:" + off: "Laptop"})
    office.asked = 0
    await tv.start()
    await tv.see("PC văn phòng", "MAY-CHOI-GAME", "Laptop", "Đang bật. Bấm OK để vào.")
    await until("hỏi hình nền cả hai PC đang bật", lambda: office.asked and plain.asked)
    await asyncio.sleep(1)
    wall_shown(await tv.shot("man_dau"))
    await tv.key("DPAD_RIGHT")
    await tv.shot("may_khong_co_hinh")
    await tv.key("DPAD_RIGHT")
    await tv.see("Đang tắt hoặc mất mạng. Giữ OK để quên máy này.")
    await tv.shot("may_dang_tat")
    await tv.adb("shell", "input", "keyevent", "--longpress", "KEYCODE_DPAD_CENTER")
    await tv.see("Quên Laptop?")
    await tv.shot("quen_may")
    await tv.key("BACK", "DPAD_RIGHT", "DPAD_RIGHT", "DPAD_CENTER")
    await tv.see("TV làm màn hình thứ 2 của PC", "Tự mở khi bật tay cầm", "Kiểm tra cập nhật")
    await tv.key("DPAD_CENTER")
    img = await tv.shot("cai_dat")
    x = (await tv.adb("exec-out", "uiautomator", "dump", "/dev/tty")).decode("utf-8", "replace")
    l, t, r, b = map(int, re.search(r' focused="true"[^>]* bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', x).groups())
    ring = [img.getpixel(p) for p in ((l + 2, (t + b) // 2), (r - 3, (t + b) // 2), ((l + r) // 2, t + 2), ((l + r) // 2, b - 3))]
    assert all(min(c) > 230 for c in ring), f"khung chọn phải đủ bốn cạnh, đang là {ring}"
    await tv.key("BACK")

    # mở bằng tay cầm: vào thẳng PC gần nhất, bằng khoá thiết bị
    n = len(office.auth)
    await tv.start("--ez", "pad", "true")
    await until("tự vào PC", lambda: len(office.auth) > n)
    assert office.auth[-1]["token"] == "t" * 64 and "pass" not in office.auth[-1] and office.auth[-1]["disp"] == 1, office.auth[-1]

    # PC ngắt, PC báo sai tài khoản
    await until("đã nối", lambda: len(office.socks) > 1)
    await office.socks[-1].close(code=4001)
    await tv.see("PC đã ngắt kết nối.")
    await tv.shot("pc_ngat")
    await tv.see("Đang bật. Bấm OK để vào.")
    assert (await tv.adb("shell", "pidof", PKG)).strip(), "app đã thoát giữa chừng"


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    asyncio.run(asyncio.wait_for(main(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])), 600))
