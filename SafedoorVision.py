#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
SafeDoor 비전 + 방범 상황 판단 모듈 (Raspberry Pi 5)

역할
  1) 카메라 프레임에서 YOLO(NCNN)로 사람·위험물 인식
  2) 다른 팀원 센서 프로그램(초음파·가속도·키패드)이 보낸 이벤트와 합쳐
     상태 머신으로 방범 상황 판단
  3) 방문 사진 저장, 알림 문장 생성 (실제 전송은 notify()만 교체)

실행
  python3 safedoor_vision.py --export        # 최초 1회: yolo26n.pt -> NCNN 변환
  python3 safedoor_vision.py                 # 실제 실행 (Pi 카메라, 실시간 화면 표시)
  python3 safedoor_vision.py --usb 0         # USB 웹캠 사용
  python3 safedoor_vision.py --always-near   # 초음파 없이 책상에서 테스트
  python3 safedoor_vision.py --headless      # 화면 없이 실행 (SSH 접속, 실제 운용)
  화면 창에서 q 키를 누르면 종료

센서 이벤트 (UDP 127.0.0.1:5005, JSON 한 줄)
  {"type":"dist","value":0.82}   초음파 거리(m)
  {"type":"handle"}              문고리 회전 1회
  {"type":"keypad"}              키패드 누름 1회
  {"type":"knock"}               두들김 1회
  터미널 테스트: echo '{"type":"handle"}' | nc -u -w0 127.0.0.1 5005
"""
import argparse
import json
import os
import queue
import shutil
import socket
import sys
import threading
import time
from collections import Counter, deque
from enum import Enum

import cv2

# ───────────── 설정값 (시연 환경에 맞춰 조정) ─────────────
MODEL_PT = "yolo26n.pt"
MODEL_DIR = "yolo26n_ncnn_model"
IMGSZ = 320          # 작을수록 빠름. 칼처럼 작은 물체가 안 잡히면 416~480으로
CONF = 0.40          # 신뢰도 하한
DANGER = {"knife": "칼", "scissors": "가위", "baseball bat": "야구방망이"}  # COCO 클래스 이름

APPROACH_DIST_M = 1.0      # 이 거리 안에
APPROACH_HOLD_S = 5.0      # 이 시간 이상 머물면 카메라 판단 시작
NO_PERSON_GIVEUP_S = 10.0  # 접근 감지 후 이 시간 동안 사람이 안 잡히면 대기로
LOITER_S = 30.0            # 모르는 사람이 이 시간 넘게 머물면 서성임
KNOCK_COUNT, KNOCK_WINDOW_S = 3, 10.0  # 10초 안에 3번 이상 두들기면 반복 두들김
SNAP_INTERVAL_S = 3.0      # 감시 중 촬영 간격
LEAVE_S = 8.0              # 사람이 이 시간 동안 안 보이면 떠난 것으로
VOTE_N, VOTE_K = 5, 3      # 최근 5프레임 중 3번 이상 보여야 '확정' (한 프레임 오탐 방지)
REALERT_S = 10.0           # 횟수만 늘었을 때(문고리 1회->3회) 다시 알리는 최소 간격

# 얼굴 인식 (face/SafeDoor_OpenCV 의 YuNet + SFace, face_db/*.npy 가 등록자)
FACE_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "face", "SafeDoor_OpenCV")
FACE_THRESHOLD = 0.5       # SFace 코사인 유사도 기준 (높을수록 엄격)
FACE_CONFIRM = 2           # 같은 등록자가 이 횟수 이상 인식되면 '등록자'로 확정
FACE_UNKNOWN_N = 4         # 등록자 없이 '모르는 얼굴'이 이 횟수 쌓이면 바로 감시로
FACE_TRY_S = 5.0           # 사람 확인 후 이 시간 동안 얼굴을 못 맞추면 '모르는 사람'으로

EVENT_PORT = 5005
BASE_DIR = os.path.expanduser("~/safedoor")
TMP_DIR = os.path.join(BASE_DIR, "tmp")            # 방문 중 임시 사진 (아무 일 없으면 삭제)
EVIDENCE_DIR = os.path.join(BASE_DIR, "evidence")  # 방범 상황 사진 (보관)


class State(Enum):
    IDLE = "대기"          # 초음파만 감시, YOLO 안 돌림
    APPROACH = "접근 감지"  # 카메라 켜고 사람 확인 + 얼굴 비교
    WATCH = "감시"          # 모르는 사람, 3초마다 촬영하며 신호 대기
    ALERT = "방범 상황"     # 알림 전송, 사진 보관


class Vote:
    """최근 N프레임 중 K번 이상 True면 확정."""

    def __init__(self, n=VOTE_N, k=VOTE_K):
        self.buf = deque(maxlen=n)
        self.k = k

    def push(self, v):
        self.buf.append(bool(v))
        return sum(self.buf) >= self.k


# ───────────── 다른 팀원 코드로 교체할 연결부 ─────────────
_face = None   # FaceRecognition 객체 (load_face()에서 생성, 실패하면 None)


def load_face():
    """face/SafeDoor_OpenCV/recognize_face.py 의 FaceRecognition을 불러온다."""
    global _face
    try:
        sys.path.insert(0, FACE_DIR)
        from recognize_face import FaceRecognition
        _face = FaceRecognition(FACE_THRESHOLD)
        print("[얼굴] 등록자:", ", ".join(name for name, _ in _face.database))
    except Exception as e:
        _face = None
        print("[얼굴] 얼굴 인식 불가 -> 모든 사람을 '모르는 사람'으로 처리:", e)


def check_face(frame):
    """YuNet(얼굴 검출) + SFace(등록자 비교). 메인 루프에서 매 프레임 실행.
    각 항목: {'status': 'registered'|'unknown'|'low_quality', 'name', 'similarity', 'bbox'}"""
    if _face is None:
        return []
    return _face.recognize_faces(frame)


def faces_in_persons(faces, person_boxes):
    """YOLO person 박스 안에 있는 얼굴만 (판단에 사용)."""
    out = []
    for r in faces:
        x, y, w, h = r["bbox"]
        cx, cy = x + w / 2, y + h / 2
        if any(x1 <= cx <= x2 and y1 <= cy <= y2 for x1, y1, x2, y2 in person_boxes):
            out.append(r)
    return out


def draw_faces(img, faces):
    for r in faces:
        x, y, w, h = r["bbox"]
        if r["status"] == "registered":
            color, label = (0, 255, 0), f"{r['name']} {r['similarity']:.2f}"
        elif r["status"] == "unknown":
            color, label = (0, 165, 255), f"Unknown {r['similarity']:.2f}"
        else:
            color, label = (0, 255, 255), "Face too small"
        cv2.rectangle(img, (x, y), (x + w, y + h), color, 2)
        cv2.putText(img, label, (max(0, x), max(20, y - 8)), cv2.FONT_HERSHEY_SIMPLEX, 0.6, color, 2)


def notify(text, image_path=None):
    """휴대폰 알림/음성 경고. 지금은 출력만 함. 텔레그램·블루투스·TTS 담당 코드로 교체."""
    print(f"[알림] {text}" + (f"  (사진: {image_path})" if image_path else ""))


# ───────────── 하드웨어 ─────────────
class Detector:
    def __init__(self, model_dir=MODEL_DIR):
        from ultralytics import YOLO
        self.model = YOLO(model_dir, task="detect")

    def __call__(self, frame):
        r = self.model(frame, imgsz=IMGSZ, conf=CONF, verbose=False)[0]
        dets = []
        for b in r.boxes:
            name = r.names[int(b.cls)]
            dets.append((name, float(b.conf), tuple(int(v) for v in b.xyxy[0].tolist())))
        return dets, r.plot   # r.plot()은 박스 그린 이미지. 저장할 때만 호출


class Camera:
    def __init__(self, usb_index=None):
        self.picam = None
        self.cap = None
        if usb_index is None:
            try:
                from picamera2 import Picamera2
                self.picam = Picamera2()
                cfg = self.picam.create_preview_configuration(
                    main={"size": (640, 480), "format": "RGB888"})
                self.picam.configure(cfg)
                self.picam.start()
                return
            except Exception as e:  # 모듈 없음/카메라 없음
                print("[카메라] Picamera2 사용 불가 -> USB 카메라 0번 사용:", e)
                usb_index = 0
        self.cap = cv2.VideoCapture(usb_index)
        self.cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
        self.cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)

    def read(self):
        if self.picam:
            return self.picam.capture_array()   # RGB888 설정이지만 실제 배열은 BGR 순서
        ok, f = self.cap.read()
        return f if ok else None

    def close(self):
        if self.picam:
            self.picam.stop()
        if self.cap:
            self.cap.release()


def start_event_listener(q, port=EVENT_PORT):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", port))
    except OSError:
        raise SystemExit(f"[오류] UDP {port} 포트가 이미 사용 중입니다. SafedoorVision.py가 이미 실행 중인지 확인하세요.\n"
                         f"       확인: ss -ulpn | grep {port}   종료: pkill -f SafedoorVision.py")

    def run():
        while True:
            data, _ = sock.recvfrom(256)
            try:
                q.put(json.loads(data.decode()))
            except ValueError:
                print("[이벤트] 형식 오류:", data)

    threading.Thread(target=run, daemon=True).start()


# ───────────── 판단 로직 (상태 머신) ─────────────
class SafeDoor:
    def __init__(self, always_near=False):
        self.always_near = always_near
        self.dist = 9.9
        self.reset()

    def reset(self):
        self.state = State.IDLE
        self.near_since = None
        self.approach_at = None
        self.visit_start = None
        self.last_seen = None
        self.last_snap = 0.0
        self.visit_dir = None
        self.handle = 0
        self.keypad = 0
        self.knocks = deque()
        self.sent = set()           # 이미 알린 사유
        self.sent_text = None
        self.last_alert = 0.0
        self.v_person = Vote()
        self.v_danger = {k: Vote() for k in DANGER}
        self.danger_seen = set()
        self.person_at = None       # 접근 단계에서 사람이 처음 확정된 시각
        self.face_hits = Counter()  # 등록자 이름별 인식 횟수
        self.face_unknown = 0       # '모르는 얼굴' 인식 횟수

    def near(self):
        return self.always_near or self.dist <= APPROACH_DIST_M

    # 센서 이벤트 ----------------------------------------
    def on_event(self, ev, now):
        t = ev.get("type")
        if t == "dist":
            self.dist = float(ev.get("value", 9.9))
            return
        if t == "handle":
            self.handle += 1
        elif t == "keypad":
            self.keypad += 1
        elif t == "knock":
            self.knocks.append(now)
        else:
            return
        if self.state == State.IDLE:      # 초음파가 놓쳐도 문을 건드리면 바로 카메라 판단
            self.enter_approach(now)

    # 상태별 처리 -----------------------------------------
    def step_idle(self, now):
        if self.state != State.IDLE:
            return
        if self.near():
            if self.near_since is None:
                self.near_since = now
            if now - self.near_since >= APPROACH_HOLD_S:
                self.enter_approach(now)
        else:
            self.near_since = None

    def enter_approach(self, now):
        self.state = State.APPROACH
        self.approach_at = now
        self.visit_dir = os.path.join(TMP_DIR, time.strftime("%Y%m%d_%H%M%S", time.localtime(now)))
        print("[상태] 접근 감지 -> 카메라 판단 시작")

    def step_vision(self, now, frame, dets, annotate, faces=()):
        names = [d[0] for d in dets]
        person_ok = self.v_person.push("person" in names)
        if "person" in names:
            self.last_seen = now
        for k, v in self.v_danger.items():
            if v.push(k in names):
                self.danger_seen.add(k)

        # 얼굴 판단: YuNet은 메인 루프에서 매 프레임 돌고, 여기서는 그 결과를
        # 접근·감시 단계에서 사람이 확인될 때만 등록자 판단에 사용한다
        # (처음엔 고개를 돌리고 있을 수 있으므로 한 프레임으로 결정하지 않는다)
        if self.state in (State.APPROACH, State.WATCH) and person_ok and not self.danger_seen:
            boxes = [d[2] for d in dets if d[0] == "person"]
            for r in faces_in_persons(faces, boxes):
                if r["status"] == "registered":
                    self.face_hits[r["name"]] += 1
                elif r["status"] == "unknown":
                    self.face_unknown += 1
            if self.face_hits:
                name, cnt = self.face_hits.most_common(1)[0]
                if cnt >= FACE_CONFIRM:
                    notify(f"{name}님이 왔습니다.")
                    self.finish(keep=False)
                    return

        if self.state == State.APPROACH and not self.danger_seen:
            if person_ok:
                if self.person_at is None:
                    self.person_at = now
                early = not self.face_hits and self.face_unknown >= FACE_UNKNOWN_N
                if early or now - self.person_at >= FACE_TRY_S:   # 시간 초과면 일단 감시 (감시 중에도 얼굴 계속 확인)
                    self.state = State.WATCH
                    self.visit_start = now
                    print(f"[상태] 모르는 사람 -> 감시 (모르는 얼굴 {self.face_unknown}회)")
            elif now - self.approach_at > NO_PERSON_GIVEUP_S:
                print("[상태] 사람 미확인 -> 대기")
                self.finish(keep=False)
                return

        if self.state in (State.WATCH, State.ALERT) and now - self.last_snap >= SNAP_INTERVAL_S:
            self.save(annotate(), now)
            self.last_snap = now

        reasons = self.collect_reasons(now)
        new_kind = bool(set(reasons) - self.sent)
        updated = reasons and list(reasons.values()) != self.sent_text and now - self.last_alert >= REALERT_S
        if new_kind or updated:
            self.raise_alert(reasons, now, annotate())

        if self.state in (State.WATCH, State.ALERT):
            far = self.always_near or not self.near()
            if far and (self.last_seen is None or now - self.last_seen >= LEAVE_S):
                if self.state == State.ALERT:
                    stay = int(self.last_seen - self.visit_start)
                    notify(f"방문자가 떠났습니다. 체류 {stay}초. 사진은 {self.visit_dir}에 보관했습니다.")
                    self.finish(keep=True)
                else:
                    print("[상태] 신호 없이 떠남 -> 임시 사진 삭제, 대기")
                    self.finish(keep=False)

    def collect_reasons(self, now):
        r = {}
        for k in sorted(self.danger_seen):           # 위험물은 어느 단계든 무조건
            r["danger_" + k] = f"{DANGER[k]} 탐지"
        if self.state in (State.WATCH, State.ALERT):  # 나머지는 모르는 사람일 때만
            if self.handle:
                r["handle"] = f"문고리 {self.handle}회 회전"
            if self.keypad:
                r["keypad"] = f"키패드 {self.keypad}회 입력"
            while self.knocks and now - self.knocks[0] > KNOCK_WINDOW_S:
                self.knocks.popleft()
            if len(self.knocks) >= KNOCK_COUNT:
                r["knock"] = f"{KNOCK_WINDOW_S:.0f}초 안에 {len(self.knocks)}회 두들김"
            if self.visit_start and now - self.visit_start >= LOITER_S:
                r["loiter"] = f"{LOITER_S:.0f}초 이상 서성임"
        return r

    def raise_alert(self, reasons, now, img):
        if self.visit_start is None:
            self.visit_start = now
        if self.state != State.ALERT:                 # 임시 사진 폴더를 증거 폴더로 옮김
            dst = os.path.join(EVIDENCE_DIR, os.path.basename(self.visit_dir))
            os.makedirs(EVIDENCE_DIR, exist_ok=True)
            if os.path.isdir(self.visit_dir):
                shutil.move(self.visit_dir, dst)
            self.visit_dir = dst
            self.state = State.ALERT
        path = self.save(img, now)
        secs = int(now - self.visit_start)
        notify(f"[SafeDoor 경고] 모르는 사람이 {secs}초째 문 앞에 있습니다 - " + ", ".join(reasons.values()), path)
        self.sent |= set(reasons)
        self.sent_text = list(reasons.values())
        self.last_alert = now

    def save(self, img, now):
        os.makedirs(self.visit_dir, exist_ok=True)
        stamp = time.strftime("%H%M%S", time.localtime(now)) + f"_{int(now * 1000) % 1000:03d}"
        path = os.path.join(self.visit_dir, stamp + ".jpg")
        cv2.imwrite(path, img)
        return path

    def finish(self, keep):
        if not keep and self.visit_dir and self.visit_dir.startswith(TMP_DIR) and os.path.isdir(self.visit_dir):
            shutil.rmtree(self.visit_dir)
        dist = self.dist
        self.reset()
        self.dist = dist


# ───────────── 실시간 화면 표시 ─────────────
# cv2.putText는 한글을 못 그리므로 화면 글자는 영어로 표시
STATE_EN = {State.IDLE: "IDLE", State.APPROACH: "APPROACH", State.WATCH: "WATCH", State.ALERT: "ALERT"}
STATE_COLOR = {State.IDLE: (200, 200, 200), State.APPROACH: (0, 255, 255),
               State.WATCH: (0, 165, 255), State.ALERT: (0, 0, 255)}   # BGR


def draw_overlay(img, door, fps, now):
    color = STATE_COLOR[door.state]
    dist = "always-near" if door.always_near else f"{door.dist:.2f}m"
    stay = f"{int(now - door.visit_start)}s" if door.visit_start else "-"
    knocks = sum(1 for t in door.knocks if now - t <= KNOCK_WINDOW_S)
    lines = [
        (f"STATE {STATE_EN[door.state]}", color),
        (f"FPS {fps:.1f}", (0, 255, 255)),
        (f"DIST {dist}  STAY {stay}", (255, 255, 255)),
        (f"HANDLE {door.handle}  KEYPAD {door.keypad}  KNOCK {knocks}", (255, 255, 255)),
    ]
    if door.danger_seen:
        lines.append(("DANGER " + ",".join(sorted(door.danger_seen)), (0, 0, 255)))
    for i, (text, c) in enumerate(lines):
        y = 30 + i * 28
        cv2.putText(img, text, (10, y), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 0), 4)  # 검은 테두리
        cv2.putText(img, text, (10, y), cv2.FONT_HERSHEY_SIMPLEX, 0.7, c, 2)
    if door.state == State.ALERT:                                    # 방범 상황이면 빨간 테두리
        h, w = img.shape[:2]
        cv2.rectangle(img, (0, 0), (w - 1, h - 1), (0, 0, 255), 8)
    return img


# ───────────── 메인 루프 ─────────────
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--export", action="store_true", help="yolo26n.pt를 NCNN으로 변환하고 종료")
    ap.add_argument("--usb", type=int, default=None, help="USB 카메라 번호 (기본: Pi 카메라)")
    ap.add_argument("--always-near", action="store_true", help="초음파 없이 항상 가까이 있다고 가정")
    ap.add_argument("--headless", action="store_true", help="화면 없이 실행 (SSH 접속 등)")
    args = ap.parse_args()
    show = not args.headless

    if args.export:
        from ultralytics import YOLO
        YOLO(MODEL_PT).export(format="ncnn", imgsz=IMGSZ)
        return

    load_face()
    q = queue.Queue()
    start_event_listener(q)
    det = Detector()
    cam = Camera(args.usb)
    door = SafeDoor(args.always_near)
    print("[시작] 상태:", door.state.value)

    n, t0, prev = 0, time.time(), door.state
    last, fps = time.time(), 0.0
    try:
        while True:
            now = time.time()
            while True:                       # 1) 쌓인 센서 신호 처리
                try:
                    door.on_event(q.get_nowait(), now)
                except queue.Empty:
                    break

            if door.state == State.IDLE:      # 2) 대기: 거리만 확인
                door.step_idle(now)
                if not show and door.state == State.IDLE:
                    time.sleep(0.05)          # 화면 없이 돌 때만 YOLO를 쉬어 CPU·발열 절약
                    continue

            frame = cam.read()                # 3) 프레임 1장 + YOLO
            if frame is None:
                time.sleep(0.01)
                continue
            dets, annotate = det(frame)
            img = annotate().copy()           # 박스 그린 이미지 (저장·표시에 같이 사용)
            faces = check_face(frame)         # YuNet + SFace: 상태와 관계없이 매 프레임 실행
            draw_faces(img, faces)

            if door.state != State.IDLE:      # 4) 판단은 대기가 아닐 때만
                door.step_vision(now, frame, dets, lambda: img, faces)

            t = time.time()                   # FPS (부드럽게 보이도록 평균)
            cur = 1.0 / max(t - last, 1e-6)
            fps = cur if fps == 0 else fps * 0.9 + cur * 0.1
            last = t

            if show:                          # 5) 실시간 화면
                cv2.imshow("SafeDoor", draw_overlay(img.copy(), door, fps, now))
                if cv2.waitKey(1) & 0xFF == ord("q"):
                    break
            if door.state != prev:
                print("[상태]", prev.value, "->", door.state.value)
                prev = door.state
            n += 1
            if time.time() - t0 >= 5:
                print(f"[성능] {n / (time.time() - t0):.1f} FPS")
                n, t0 = 0, time.time()
    except KeyboardInterrupt:
        pass
    finally:
        cam.close()
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()