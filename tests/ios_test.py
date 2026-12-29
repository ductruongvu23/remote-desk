"""Thử app iPhone trên iOS Simulator với PC giả: ghép bằng nội dung mã QR, nhận hình qua đường UDP mã hoá (mạng giả mất gói),
nhận chữ chép và file từ PC, PC ngắt, về màn đầu thì hiện hình nền của PC. CI chạy sau `bash ios/build.sh --test`.

Chạy trên Mac: python tests/ios_test.py <thư mục để ảnh>      Cần: Simulator đang mở, đã cài app; các gói của web_client_test.py
"""
import asyncio, hashlib, json, pathlib, ssl, subprocess, sys, tempfile, urllib.parse

import numpy as np
from PIL import Image

from tv_test import picture, until
from web_client_test import COLORS, H, W, FakePC, UdpPC, h264_frame

PKG = "vn.vdt.remotedesk"


async def sim(*a):
    r = await asyncio.to_thread(subprocess.run, ["xcrun", "simctl", *a], capture_output=True, timeout=60)
    assert r.returncode == 0, (a, r.stderr[-400:])
    return r.stdout


async def launch(*args):
    await sim("launch", "--terminate-running-process", "booted", PKG, *args)


async def shot(out, name):
    f = out / f"noi_{name}.png"
    await sim("io", "booted", "screenshot", str(f))
    return np.array(Image.open(f).convert("RGB")).astype(int)


async def see(out, name, order, wait=20):
    """Chờ tới khi bốn góc hình của PC đúng màu. App đứng dọc nên hình 16:9 nằm giữa, rộng hết màn."""
    for _ in range(wait):
        a = await shot(out, name)
        h, w, _ = a.shape
        hh = w * H // W
        top, qy, qx = (h - hh) // 2, hh // 4, w // 4  # mỗi góc màu rộng một phần tư hình
        got = ""
        for y in (top, top + hh - qy):
            for x in (0, w - qx):
                c = np.median(a[y + 5 : y + qy - 5, x + 5 : x + qx - 5], (0, 1))
                got += min(COLORS, key=lambda k: abs(c - COLORS[k]).sum())  # ảnh Simulator theo hệ màu P3 nên chỉ so màu gần nhất
        if got == order:
            return
        await asyncio.sleep(.5)
    raise AssertionError(f"{name}: bốn góc là {got}, đúng ra phải là {order}")


def blue(a):
    """Phần màn hình có màu xanh của hình nền mẫu (nền app chỉ có xám, trắng)."""
    return float(((a[:, :, 2] > 100) & (a[:, :, 2] - a[:, :, 0] > 45)).mean())


async def main(out):
    out.mkdir(parents=True, exist_ok=True)
    pc = FakePC("PC văn phòng")
    pc.wall = picture(1280, 800, ((60, 110, 190), (250, 190, 150)), [(70, 90, 140), (45, 60, 100), (20, 30, 55)])
    with tempfile.TemporaryDirectory() as tmp:
        await pc.start(pathlib.Path(tmp))
    udp = pc.udp = (await asyncio.get_running_loop().create_datagram_endpoint(UdpPC, local_addr=("127.0.0.1", pc.port)))[1]
    crt = await asyncio.to_thread(ssl.get_server_certificate, ("127.0.0.1", pc.port))
    qr = "remotedesk://pair?" + urllib.parse.urlencode({
        "n": pc.name, "a": f"127.0.0.1:{pc.port}", "c": "ma-ghep", "f": hashlib.sha256(ssl.PEM_cert_to_DER_cert(crt)).hexdigest(),
    }, quote_via=urllib.parse.quote)
    try:
        # ghép bằng mã QR rồi nhận hình: khung nào cũng mất gói nhưng app dựng lại được, không mất khung
        await launch("--pair", qr)
        a = await until("iPhone gửi mã ghép", lambda: pc.auth and pc.auth[0])
        assert a["pair"] == "ma-ghep" and a["hevc"] and a["udp"] and "pass" not in a, a
        await until("hình chuyển sang UDP", lambda: udp.peer)
        await see(out, "hinh", "RGBY")
        pc.frame = h264_frame("BRYG")
        await see(out, "hinh_doi", "BRYG")
        await until("app dựng lại mảnh bị mất", lambda: udp.stats[1] > 20)
        assert udp.stats[2] == 0, f"mảnh nhận, dựng lại, khung mất: {udp.stats}"

        # PC khoá màn hình: nói lý do thay cho hình đứng im; mở khoá thì hình hiện lại
        pc.hold, pc.dark = True, "PC đang khoá hoặc Windows đang hỏi quyền quản trị. Mở khoá hay trả lời ngay trên PC, hình sẽ tự hiện lại."
        await asyncio.sleep(3)
        await shot(out, "pc_khoa")
        pc.hold, pc.dark = False, None
        await see(out, "mo_khoa", "BRYG")

        # chữ vừa chép và file PC gửi
        s = pc.socks[-1]
        await s.send_str(json.dumps({"t": "clip", "s": "chép từ PC"}))
        await s.send_str(json.dumps({"t": "file", "id": "ma-file", "name": "ghi chú.txt", "size": 1800000}))
        f = pathlib.Path((await sim("get_app_container", "booted", PKG, "data")).decode().strip(), "Documents", "Nhận từ PC", "ghi chú.txt")
        await until("iPhone nhận file", lambda: f.exists() and f.stat().st_size == 1800000)
        assert (await sim("pbpaste", "booted")).decode().strip() == "chép từ PC"
        await shot(out, "nhan_file")

        # PC ngắt
        assert not s.closed, "app tự ngắt giữa chừng"
        await s.close(code=4001)
        await asyncio.sleep(1.5)
        await shot(out, "pc_ngat")

        # mở lại app: PC đã lưu, hình nền lấy bằng khoá thiết bị trong Keychain
        await launch()
        await until("iPhone hỏi hình nền", lambda: pc.asked)
        await asyncio.sleep(1.5)
        n = blue(await shot(out, "man_dau"))
        assert n > .08, f"màn đầu phải có hình nền của PC, mới thấy {n:.1%}"

        # PC tắt: vẫn nhận ra máy nhưng xám và tối
        await pc.runner.cleanup()
        await launch()
        await asyncio.sleep(7)
        n = blue(await shot(out, "pc_tat"))
        assert n < .01, f"PC đã tắt mà hình nền vẫn còn màu {n:.1%}"
        assert PKG in (await sim("spawn", "booted", "launchctl", "list")).decode(), "app đã thoát giữa chừng"
    except BaseException:
        await shot(out, "loi")
        raise
    print("ios_test OK")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    asyncio.run(asyncio.wait_for(main(pathlib.Path(sys.argv[1])), 240))
