# -*- coding: utf-8 -*-
"""
휴대폰 실시간 카메라 보기 (텔레그램 /live)

  텔레그램 /live -> C P4 -> UDP 5005 {"type":"live","value":1} -> safedoor_camera.py 가 받아서
  LiveStream.handle_event() -> 카메라를 켜 두고 링크를 텔레그램으로 보냄
  휴대폰 브라우저에서 링크를 열면 MJPEG 영상 (YOLO 박스가 그려진 화면, 대기 중이면 원본 화면)

  - 같은 와이파이(내부망)에서만 열림: http://<Pi IP>:8080/live?key=...
  - 요청마다 새 key를 만들고, key가 맞아야 영상이 나옴
  - LIVE_MAX_S 뒤 자동 종료, 또는 /live off
  - 판단 로직(SafeDoorCam)은 건드리지 않음. 메인 루프가 프레임만 넘겨줌
"""
import hmac
import secrets
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

import cv2

LIVE_PORT = 8080        # config.h LIVE_HTTP_PORT 와 같게
LIVE_MAX_S = 300.0      # 한 번 요청하면 5분 동안 보기
LIVE_FPS = 8.0          # 휴대폰으로 보내는 최대 초당 프레임
LIVE_JPEG_QUALITY = 70
LIVE_WIDTH = 640        # 이보다 크면 줄여서 보냄

PAGE = """<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SafeDoor 실시간</title>
<style>body{{margin:0;background:#000;color:#ccc;font-family:sans-serif;text-align:center}}
img{{width:100%;max-width:960px}}p{{margin:8px}}</style></head>
<body><img src="/stream?key={key}"><p>SafeDoor 실시간 카메라</p></body></html>"""


def lan_ip():
    """Pi의 내부망 IP (실제로 패킷을 보내지는 않음)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


class LiveStream:
    def __init__(self, notify, port=LIVE_PORT):
        self.notify = notify
        self.port = port
        self.key = None
        self.until = 0.0
        self.clients = 0
        self.jpeg = None
        self.last_push = 0.0
        self.cond = threading.Condition()
        self.server = None

    # 메인 루프에서 호출 ---------------------------------------
    def handle_event(self, ev, now):
        """live 이벤트면 처리하고 True (판단 로직으로 넘기지 않음)."""
        if ev.get("type") != "live":
            return False
        if ev.get("value"):
            self.start(now)
        else:
            self.stop("요청")
        return True

    def active(self, now):
        if self.key and now >= self.until:
            self.stop("시간 종료")
        return self.key is not None

    def push(self, frame, now):
        """보는 사람이 있을 때만 JPEG로 바꿔서 넘김 (CPU 절약)."""
        if not self.key or self.clients == 0 or now - self.last_push < 1.0 / LIVE_FPS:
            return
        self.last_push = now
        h, w = frame.shape[:2]
        if w > LIVE_WIDTH:
            frame = cv2.resize(frame, (LIVE_WIDTH, int(h * LIVE_WIDTH / w)))
        ok, buf = cv2.imencode(".jpg", frame, [cv2.IMWRITE_JPEG_QUALITY, LIVE_JPEG_QUALITY])
        if ok:
            with self.cond:
                self.jpeg = buf.tobytes()
                self.cond.notify_all()

    # 시작 / 종료 ----------------------------------------------
    def start(self, now):
        if not self.ensure_server():
            self.notify(f"📹 실시간 보기 실패: {self.port}번 포트를 열 수 없습니다.")
            return
        self.key = secrets.token_urlsafe(9)
        self.until = now + LIVE_MAX_S
        url = f"http://{lan_ip()}:{self.port}/live?key={self.key}"
        print(f"[실시간] 시작 {url}")
        self.notify("\n".join(["📹 실시간 카메라",
                               url,
                               "같은 와이파이에 연결된 휴대폰에서 열어주세요.",
                               f"⏱ {int(LIVE_MAX_S // 60)}분 뒤 자동 종료 · 끄기: /live off"]))

    def stop(self, why):
        if self.key is None:
            return
        print(f"[실시간] 종료 ({why})")
        self.key = None
        with self.cond:
            self.jpeg = None
            self.cond.notify_all()          # 보고 있던 연결도 끊김

    # HTTP 서버 ------------------------------------------------
    def ensure_server(self):
        if self.server:
            return True
        live = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def key_ok(self, query):
                given = parse_qs(query).get("key", [""])[0]
                k = live.key
                return bool(k) and hmac.compare_digest(given.encode(), k.encode())

            def do_GET(self):
                url = urlparse(self.path)
                if not self.key_ok(url.query):
                    self.send_error(403, "expired or wrong key - send /live again")
                    return
                if url.path == "/live":
                    body = PAGE.format(key=live.key).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif url.path == "/stream":
                    self.stream()
                else:
                    self.send_error(404)

            def stream(self):
                self.send_response(200)
                self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                key = live.key
                with live.cond:
                    live.clients += 1
                try:
                    last = None
                    while live.key == key:
                        with live.cond:
                            live.cond.wait_for(lambda: live.jpeg is not last or live.key != key, timeout=2.0)
                            jpeg = live.jpeg
                        if live.key != key or jpeg is None or jpeg is last:
                            continue
                        last = jpeg
                        self.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: "
                                         + str(len(jpeg)).encode() + b"\r\n\r\n" + jpeg + b"\r\n")
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    with live.cond:
                        live.clients -= 1

        try:
            self.server = ThreadingHTTPServer(("0.0.0.0", self.port), Handler)
        except OSError as e:
            print(f"[실시간] {self.port}번 포트 열기 실패: {e}")
            return False
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        print(f"[실시간] 서버 대기 (포트 {self.port})")
        return True

    def close(self):
        self.stop("프로그램 종료")
        if self.server:
            self.server.shutdown()
            self.server.server_close()
