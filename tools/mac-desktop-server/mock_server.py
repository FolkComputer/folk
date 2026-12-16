#!/usr/bin/env python3
"""A fake Mac desktop server, for trying the Folk side without a Mac
(or for testing on the table before setting the Mac up).

Speaks the same HTTP API as MacDesktopServer.swift, with a few made-up
windows drifting around a made-up desktop.

    pip install pillow
    python3 tools/mac-desktop-server/mock_server.py [port]
"""

import io
import math
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

from PIL import Image, ImageDraw

SCREEN_W, SCREEN_H = 1512, 982
START = time.time()

WINDOWS = [
    # id, app, title, x, y, w, h, color
    [101, "Safari", "folk.computer", 80, 90, 720, 520, (60, 120, 220)],
    [102, "Terminal", "zsh - 80x24", 620, 380, 560, 360, (30, 30, 30)],
    [103, "Notes", "shlorp ideas", 1040, 110, 380, 460, (240, 200, 60)],
]
HIGHLIGHT = {"id": None}


def window_rects():
    """Windows front-to-back with a little drift so things move."""
    t = time.time() - START
    out = []
    for i, (wid, app, title, x, y, w, h, color) in enumerate(WINDOWS):
        dx = int(20 * math.sin(t * 0.3 + i))
        out.append((wid, app, title, x + dx, y, w, h, color))
    # Front-to-back: the last one in WINDOWS is drawn on top.
    return list(reversed(out))


def tcl_quote(s):
    if s == "":
        return "{}"
    return "".join("\\" + c if c in '\\{}[]$"; #' else ("\\n" if c == "\n" else c) for c in s)


def draw_window(img, d, wid, app, title, x, y, w, h, color, t):
    d.rectangle([x, y, x + w, y + h], fill=(250, 250, 250), outline=(120, 120, 120))
    d.rectangle([x, y, x + w, y + 28], fill=(225, 225, 225))
    for k, c in enumerate([(255, 95, 86), (255, 189, 46), (39, 201, 63)]):
        d.ellipse([x + 10 + 20 * k, y + 8, x + 22 + 20 * k, y + 20], fill=c)
    d.text((x + 80, y + 8), f"{app} - {title}", fill=(40, 40, 40))
    # Some live-looking content.
    d.rectangle([x + 10, y + 40, x + w - 10, y + h - 10], fill=color)
    bx = x + 10 + int((w - 60) * (0.5 + 0.5 * math.sin(t * 1.5 + wid)))
    d.ellipse([bx, y + h // 2 - 20, bx + 40, y + h // 2 + 20], fill=(255, 255, 255))
    d.text((x + 20, y + 50), time.strftime("%H:%M:%S"), fill=(255, 255, 255))


def render_desktop(maxw):
    t = time.time() - START
    img = Image.new("RGB", (SCREEN_W, SCREEN_H), (90, 60, 140))
    d = ImageDraw.Draw(img)
    d.rectangle([0, 0, SCREEN_W, 24], fill=(235, 235, 235))
    d.text((12, 6), "  File  Edit  View   (mock Mac desktop)", fill=(0, 0, 0))
    for wid, app, title, x, y, w, h, color in reversed(window_rects()):
        draw_window(img, d, wid, app, title, x, y, w, h, color, t)
        if HIGHLIGHT["id"] == wid:
            d.rectangle([x - 4, y - 4, x + w + 4, y + h + 4], outline=(255, 140, 25), width=6)
    if maxw < SCREEN_W:
        img = img.resize((maxw, int(SCREEN_H * maxw / SCREEN_W)))
    return img


def render_window(wid, maxw):
    t = time.time() - START
    for w_ in window_rects():
        if w_[0] == wid:
            _, app, title, x, y, w, h, color = w_
            img = Image.new("RGB", (w, h))
            d = ImageDraw.Draw(img)
            draw_window(img, d, wid, app, title, 0, 0, w - 1, h - 1, color, t)
            if maxw < w:
                img = img.resize((maxw, int(h * maxw / w)))
            return img
    return None


def jpeg(img):
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=70)
    return buf.getvalue()


class Handler(BaseHTTPRequestHandler):
    def reply(self, body, ctype="text/plain; charset=utf-8", status=200):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        path = url.path
        screen = f"{{width {SCREEN_W} height {SCREEN_H}}}"
        if path in ("/", "/info"):
            return self.reply(f"version 1 screen {screen}\n".encode())
        if path == "/windows":
            wins = " ".join(
                "{id %d pid 1 app %s title %s x %d y %d w %d h %d layer 0}"
                % (wid, tcl_quote(app), tcl_quote(title), x, y, w, h)
                for wid, app, title, x, y, w, h, _ in window_rects())
            menubar = "{id 1 pid 1 app Menubar title {} x 0 y 0 w %d h 24 layer 25}" % SCREEN_W
            return self.reply(f"screen {screen} windows {{{menubar} {wins}}}\n".encode())
        if path == "/desktop.jpg":
            return self.reply(jpeg(render_desktop(int(q.get("w", 1280)))), "image/jpeg")
        if path.startswith("/window/") and path.endswith(".jpg"):
            img = render_window(int(path[len("/window/"):-4]), int(q.get("w", 1024)))
            if img is None:
                return self.reply(b"no such window\n", status=404)
            return self.reply(jpeg(img), "image/jpeg")
        if path == "/highlight":
            HIGHLIGHT["id"] = None if q.get("id") in (None, "none") else int(q["id"])
            return self.reply(b"ok\n")
        if path in ("/shlorp", "/raise", "/resize"):
            print(f"mock: {path} {q}")
            return self.reply(b"ok\n")
        return self.reply(b"not found\n", status=404)

    def log_message(self, fmt, *args):
        pass


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 4274
    print(f"mock mac-desktop-server on http://0.0.0.0:{port}")
    ThreadingHTTPServer(("0.0.0.0", port), Handler).serve_forever()
