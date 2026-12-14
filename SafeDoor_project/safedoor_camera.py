#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
SafeDoor 카메라 통합 실행 파일: YOLO(사람·위험물) + 얼굴 인식(YuNet + SFace)

기존 파일은 수정하지 않고 불러와서 쓴다.
  - SafedoorVision.py            : Camera, Detector, 센서 이벤트(UDP 5005), 상태 머신, 사진 저장
  - SafeDoor_OpenCV/recognize_face.py : FaceRecognition (YuNet 검출 + SFace 등록자 비교)

프레임마다 하는 일
  1) YOLO로 사람·위험물 탐지
  2) 사람 박스가 있으면 박스를 여유 있게 잘라서 그 안에서만 얼굴 확인
     (매 프레임이 아니라 FACE_EVERY_S 간격, 확인된 신원은 IDENTITY_TTL 초 동안 기억)
  3) 위험물은 카메라 켜진 뒤 DANGER_WARMUP_S 초는 무시, 이후 최근 DANGER_N 프레임 중 DANGER_K번 이상이면 '확정'
  4) 사람은 있는데 얼굴이 FACE_TRY_S 초 동안 안 잡히면 '미확인 인물' -> 감시하며 사진 계속 저장

텔레그램 알림 (방문 단위로 정리)
  - 등록자만 있음   : 도착 1번 -> 떠날 때 키패드·문고리·두드림·위험물 모아서 1번 (없으면 생략)
  - 미확인 인물 포함: 사유(위험물·문고리·키패드·반복 두드림·서성임)가 생기면 첫 경고(사진+스피커)
                      -> 이후 UPDATE_EVERY_S(5초) 간격 고정, 새로 생긴 것만 -> 떠나면 전체 요약
  - 사람은 안 보이고 센서만 반응: 방문 끝에 요약 1번

SafeDoor_project의 ./safedoor 가 P1 프로세스에서 자동 실행함 (초음파 접근 시 카메라 켬)
단독 실행 (SafedoorVision.py와 같은 폴더에서)
  python3 safedoor_camera.py                 # Pi 카메라
  python3 safedoor_camera.py --usb 0         # USB 웹캠 (노트북 테스트)
  python3 safedoor_camera.py --always-near   # 초음파 없이 테스트
  python3 safedoor_camera.py --headless      # 화면 없이
  ※ SafedoorVision.py와 같은 UDP 5005 포트를 쓰므로 둘을 동시에 실행하지 말 것
"""
import argparse
import fcntl
import json
import os
import queue
import shutil
import signal
import socket
import sys
import time
from collections import Counter, deque

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
# 이 파일은 SafeDoor_project/ 안에, SafedoorVision.py·SafeDoor_OpenCV·yolo26n_ncnn_model 은 상위 Projects/ 에 있음
# -> 두 폴더를 모두 찾음 (나중에 파일을 옮겨도 둘 중 한 곳에만 있으면 동작)
SEARCH_DIRS = [HERE, os.path.dirname(HERE)]
for _d in reversed(SEARCH_DIRS):
    sys.path.insert(0, _d)
import SafedoorVision as sv  # noqa: E402  (기존 파일 그대로 사용)
from live_stream import LiveStream  # noqa: E402  (휴대폰 실시간 보기)
from SafedoorVision import State  # noqa: E402

# ───────────── 설정값 ─────────────
FACE_DIRS = [os.path.join(d, sub) for d in SEARCH_DIRS
             for sub in ("SafeDoor_OpenCV", os.path.join("face", "SafeDoor_OpenCV"))]
FACE_THRESHOLD = 0.5      # SFace 코사인 유사도 기준
FACE_EVERY_S = 0.3        # 얼굴 확인 간격 (매 프레임 X)
FACE_CONFIRM = 2          # 같은 등록자가 이 횟수 이상 나오면 확정
UNKNOWN_CONFIRM = 3       # '모르는 얼굴'이 IDENTITY_TTL 안에 이 횟수 이상이면 모르는 사람 확정
IDENTITY_TTL = 5.0        # 확인된 신원을 기억하는 시간(초)
FACE_TRY_S = 5.0          # 사람은 있는데 이 시간 동안 얼굴 판정이 안 되면 '미확인 인물'
CROP_MARGIN = 0.15        # 사람 박스를 위아래좌우로 늘리는 비율
sv.DANGER.setdefault("cutter", "커터칼")   # 파인튜닝 모델의 커터칼 클래스 (SafedoorVision.py는 수정하지 않음)
DANGER_CONF = 0.10       # 기본(COCO) 모델의 식칼·야구방망이 신뢰도 기준 (0.2에서도 거의 안 잡혀서 낮춤, 6프레임 중 3번 규칙으로 오탐 거름)
DANGER_MODEL = os.path.join("pi_deploy", "best_ncnn_model")  # 파인튜닝 위험물 모델 (cutter, scissors)
DANGER_MODEL_CONF = 0.75  # 파인튜닝 모델(커터칼·가위) 신뢰도 기준 (0.5~0.65는 맨손·흐린 화면을 커터칼로 오탐)
DANGER_MODEL_IMGSZ = 320  # 파인튜닝 모델 입력 크기 (pi_deploy/README.txt)
DANGER_N, DANGER_K = 6, 3  # 위험물이 최근 6프레임 중 3번 이상 보이면 확정 (한 프레임 놓쳐도 유지)
DANGER_WARMUP_S = 2.0     # 카메라가 켜진 뒤 이 시간 동안은 위험물 탐지 무시 (노출 조정 중 흐린 화면 오탐)
UPDATE_EVERY_S = 5.0      # 미확인 인물: 첫 경고 뒤 추가 알림 간격 (고정)
PERSON_N, PERSON_K = 5, 3  # 사람 수: 최근 5프레임 중 3번 이상 보인 인원 (겹침·놓침으로 튀는 값 제거)
KNOWN_CONFIRM_S = 3.0     # 미확인 -> 등록자로 바꿀 때 전원 확인이 이 시간 이어져야 함
NOTICE_DIR = os.path.join(sv.BASE_DIR, "notice")   # 등록자 + 위험물 안내 사진 (보관)
ALERT_PORT = 5006         # SafeDoor_project P4로 경고/안내 전달 (UDP, 텔레그램 + 스피커)
ALERT_SPEECH = "경고합니다. 지금 녹화 중이며, 집주인에게 알림을 보냈습니다."   # 경보 때 스피커 문장
NO_PERSON_END_S = 10.0    # 감시 모드: 카메라에 사람이 이 시간 동안 안 보이면 방문 종료 (등록자·미확인·처음부터 없음 모두)
SENSOR_CONTROL_PORT = 5007  # SafeDoor_project P2: 방문 종료를 알리면 센서 끄고 초음파 다시 켬
VERBOSE = os.environ.get("SAFEDOOR_VERBOSE", "0") not in ("", "0")   # 개발용 로그
CAMERA_OFF_S = 3.0        # 대기 상태가 이 시간 이어지면 카메라 끔 (판단할 때만 켬)


# ───────────── 알림: P4(텔레그램 + 스피커)로 전달 ─────────────
_alert_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)


def notify(text, image_path=None, kind="notice", speech=""):
    """터미널 출력 + P4로 전송. 사진은 저장이 끝난 뒤(evidence/notice 폴더, 삭제 안 함) 경로만 넘김."""
    print(f"[알림] {text}" + (f"  (사진: {image_path})" if image_path else ""))
    msg = {"kind": kind, "text": text, "speech": speech,
           "photo": os.path.abspath(image_path) if image_path else ""}
    try:
        _alert_sock.sendto(json.dumps(msg, ensure_ascii=False).encode(), ("127.0.0.1", ALERT_PORT))
    except OSError:
        pass   # P4가 없으면(단독 실행) 출력만


sv.notify = notify   # SafedoorVision.py 안의 notify 호출도 이 함수로 바뀜


# ───────────── YOLO: 위험물만 낮은 기준으로 ─────────────
KEEP_CLASSES = {"person"} | set(sv.DANGER)   # person, knife, scissors, baseball bat, cutter
BOTH_MODELS = {"scissors"}   # 파인튜닝 모델이 약해서 기본(COCO) 모델 결과도 같이 씀 (기준 DANGER_CONF)

class CamDetector(sv.Detector):
    """기본 COCO 모델 + (있으면) 파인튜닝 위험물 모델을 같이 사용.
    파인튜닝 모델은 사람 인식이 약하고 오탐이 있어서 사람은 기본 모델, 위험물(cutter·scissors)만 파인튜닝 모델에서 가져옴."""
    def __init__(self, model_dir, danger_dir=None):
        super().__init__(model_dir)
        self.danger = None
        self.danger_names = set()
        if danger_dir:
            from ultralytics import YOLO
            self.danger = YOLO(danger_dir, task="detect")
            self.danger_names = {n for n in self.danger.names.values() if n in sv.DANGER}

    def __call__(self, frame):
        r = self.model(frame, imgsz=sv.IMGSZ, conf=min(DANGER_CONF, sv.CONF), verbose=False)[0]
        keep = [i for i, b in enumerate(r.boxes)
                if r.names[int(b.cls)] in KEEP_CLASSES                # 사람·위험물만 (휴대폰·의자 등은 버림)
                and (r.names[int(b.cls)] not in self.danger_names    # 파인튜닝 모델이 맡은 위험물은 제외
                     or r.names[int(b.cls)] in BOTH_MODELS)          # (가위는 두 모델 모두 사용)
                and float(b.conf) >= (DANGER_CONF if r.names[int(b.cls)] in sv.DANGER else sv.CONF)]
        r = r[keep]
        dets = [(r.names[int(b.cls)], float(b.conf), tuple(int(v) for v in b.xyxy[0].tolist()))
                for b in r.boxes]
        if self.danger is None:
            return dets, r.plot

        d = self.danger(frame, imgsz=DANGER_MODEL_IMGSZ, conf=DANGER_MODEL_CONF, verbose=False)[0]
        extra = [(d.names[int(b.cls)], float(b.conf), tuple(int(v) for v in b.xyxy[0].tolist()))
                 for b in d.boxes if d.names[int(b.cls)] in self.danger_names]
        dets += extra

        def annotate():
            img = r.plot()
            for name, conf, (x1, y1, x2, y2) in extra:
                cv2.rectangle(img, (x1, y1), (x2, y2), (0, 0, 255), 2)
                cv2.putText(img, f"{name} {conf:.2f}", (x1, max(20, y1 - 6)),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 0, 255), 2)
            return img
        return dets, annotate


# ───────────── 얼굴 인식 불러오기 ─────────────
def load_face():
    for d in FACE_DIRS:
        if os.path.isfile(os.path.join(d, "recognize_face.py")):
            sys.path.insert(0, d)
            try:
                from recognize_face import FaceRecognition
                # 텔레그램 등록(C P4)이 face_db를 쓰는 동안은 기다렸다가 읽음 (공유 잠금, 프로세스 간)
                os.makedirs(os.path.join(d, "face_db"), exist_ok=True)
                with open(os.path.join(d, "face_db", ".lock"), "a") as lock:
                    fcntl.flock(lock, fcntl.LOCK_SH)
                    face = FaceRecognition(FACE_THRESHOLD)
                print("[얼굴] 등록자:", ", ".join(n for n, _ in face.database))
                return face
            except Exception as e:
                print("[얼굴] 불러오기 실패:", e)
                break
    print("[얼굴] 얼굴 인식 불가 -> 모든 사람을 '미확인'으로 처리")
    return None


def close_camera(cam):
    """sv.Camera.close()는 stop만 해서 다시 열 때 '사용 중' 오류가 남 -> Picamera2도 닫음."""
    cam.close()
    if cam.picam:
        cam.picam.close()


def crop_box(frame, box, margin=CROP_MARGIN):
    h, w = frame.shape[:2]
    x1, y1, x2, y2 = box
    mx, my = int((x2 - x1) * margin), int((y2 - y1) * margin)
    x1, y1 = max(0, x1 - mx), max(0, y1 - my)
    x2, y2 = min(w, x2 + mx), min(h, y2 + my)
    return frame[y1:y2, x1:x2], (x1, y1)


def faces_in_person_boxes(face, frame, boxes):
    """사람 박스마다 잘라서 얼굴 확인. bbox는 원본 프레임 좌표로 되돌려 반환."""
    out = []
    if face is None:
        return out
    for box in boxes:
        crop, (ox, oy) = crop_box(frame, box)
        if crop.size == 0 or min(crop.shape[:2]) < 40:
            continue
        for r in face.recognize_faces(crop):
            x, y, bw, bh = r["bbox"]
            r["bbox"] = [x + ox, y + oy, bw, bh]
            out.append(r)
    return out


# ───────────── 메시지 모양 ─────────────
EV_LABEL = {"keypad": "키패드", "handle": "문고리 회전", "knock": "두드림"}   # 센서 이벤트 이름


def fmt_clock(t):
    return time.strftime("%H:%M:%S", time.localtime(t))


def fmt_dur(sec):
    m, s = divmod(max(0, int(sec)), 60)
    return f"{m}분 {s}초" if m else f"{s}초"


def counts_text(c, plus=False):
    """Counter -> '키패드 2회 · 두드림 3회' (plus=True면 '키패드 +2')"""
    return " · ".join(f"{EV_LABEL[k]} +{c[k]}" if plus else f"{EV_LABEL[k]} {c[k]}회"
                      for k in EV_LABEL if c[k])


_ctl_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)


def sensor_visit(active):
    """P2에 감시 모드 상태 전달: 1 = 판단 중 (1초마다), 0 = 방문 종료 -> 초음파 다시 켬."""
    try:
        _ctl_sock.sendto(json.dumps({"type": "visit", "value": 1 if active else 0}).encode(),
                         ("127.0.0.1", SENSOR_CONTROL_PORT))
    except OSError:
        pass


# ───────────── 판단 로직 (SafedoorVision.SafeDoor 확장) ─────────────
class SafeDoorCam(sv.SafeDoor):
    """방문 1회 = 접근 감지 ~ 떠남. 메시지는 방문당 세 종류뿐:
        시작 1번 (🏠 도착 / 🚨 경고) -> 진행 중 추가 알림 (미확인 인물이 있을 때만, 5초 간격 고정, 새 일만)
        -> 끝 1번 (👋 방문 기록 / ✅ 떠남 요약)
      인원: '이번 방문에서 최대 몇 명' (겹쳐서 한두 프레임 1명으로 보여도 안 바뀜)
      판정: 등록자 -> 미확인은 바로, 미확인 -> 등록자는 최대 인원 전원이 등록자로
            KNOWN_CONFIRM_S 동안 확인될 때만 (경고를 보낸 뒤에는 한 번만)
      사람은 안 보였는데 센서만 반응: 방문 끝에 요약 1번"""

    def reset(self):
        super().reset()
        self.last_face_check = 0.0
        self.known = {}               # 이번 방문에서 확정된 등록자 이름 -> 마지막 인식 시각
        self.unknown_times = deque()  # '모르는 얼굴' 인식 시각들
        self.greeted = set()          # 도착 알림 보낸 등록자
        self.danger_hist = {k: deque(maxlen=DANGER_N) for k in sv.DANGER}  # 위험물별 최근 프레임 기록
        self.danger_alarm = set()     # 경보로 올린 위험물 (미확인 인물일 때만)
        self.danger_photo = None      # 등록자 + 위험물 사진 (떠날 때 요약에 첨부)
        self.count_hist = deque(maxlen=PERSON_N)  # 최근 프레임별 사람 수
        self.persons = 0              # 지금 사람 수 (흔들림 제거)
        self.max_persons = 0          # 이번 방문 최대 인원
        self.faces = []               # 화면 표시용 최근 얼굴 결과
        self.mode = None              # None(판단 중) / "known"(등록자만) / "unknown"(미확인 인물 포함)
        self.alerted = False          # 🚨 첫 경고 보냄 (방문당 1번)
        self.downgraded = False       # 경고 뒤 '등록자였음'으로 정정함 (방문당 1번)
        self.all_ok_since = None      # 최대 인원 전원 등록자 확인이 이어진 시작 시각
        self.ev_total = Counter()     # 이번 방문 센서 이벤트 누적
        self.ev_window = Counter()    # 마지막 알림 이후 새로 생긴 센서 이벤트
        self.cam_start = None         # 이번 방문 첫 프레임 시각 (카메라 켜진 직후 오탐 무시용)
        self.next_tick = 0.0          # 추가 알림 시각 (5초 간격 고정)
        self.unknown_noticed = False  # 👤 미확인 인물 감지 알림 보냄 (방문당 1번)
        self.unknown_msgs = 0         # 이번 방문에 보낸 미확인 관련 알림 수 (👤 🚨 🔔 ℹ️)

    # 센서 이벤트 ----------------------------------------
    def on_event(self, ev, now):
        """SafeDoor_project(C)의 P1이 보내는 이벤트.
        {"type":"presence","value":1} -> 1m 이내 5초 유지 확정: 바로 카메라 판단 시작
        {"type":"presence","value":0} -> 멀어짐 (떠남 판단에 사용). 1초마다 반복 수신됨
        {"type":"handle"|"keypad"|"knock"} -> 횟수만 세고, 알림은 방문 단위로 모아서 보냄"""
        t = ev.get("type")
        if t == "reload_faces":       # 텔레그램으로 새 얼굴 등록됨
            face = load_face()
            if face is not None:
                sv._face = face
                print("[얼굴] 등록 정보 다시 불러옴")
            return
        if t == "presence":
            self.external_presence = True
            near = bool(ev.get("value"))
            was_near = self.dist <= sv.APPROACH_DIST_M
            self.dist = 0.0 if near else 9.9
            if near and not was_near and self.state == State.IDLE:
                self.enter_approach(now)
            return
        super().on_event(ev, now)
        if t in EV_LABEL:
            self.ev_total[t] += 1
            self.ev_window[t] += 1

    def step_idle(self, now):
        # C(SafeDoor_project)가 이미 1m/5초 판단을 하므로, 연동 중에는 새 접근(presence 0->1)이나
        # 문고리·노크·버튼 이벤트 때만 판단 시작. 물체가 계속 가까이 있어도 카메라를 반복해서 켜지 않음.
        if getattr(self, "external_presence", False):
            return
        super().step_idle(now)

    # 신원 상태 ------------------------------------------
    def active_known(self, now):
        """화면 표시용: 최근 IDENTITY_TTL 초 안에 인식된 등록자."""
        return [n for n, t in self.known.items() if now - t <= IDENTITY_TTL]

    def unknown_recent(self, now):
        while self.unknown_times and now - self.unknown_times[0] > IDENTITY_TTL:
            self.unknown_times.popleft()
        return len(self.unknown_times) >= UNKNOWN_CONFIRM

    def count_persons(self, n):
        """최근 PERSON_N 프레임 중 PERSON_K번 이상 보인 인원 = 지금 인원. 방문 최대 인원 갱신."""
        self.count_hist.append(n)
        top = sorted(self.count_hist, reverse=True)
        self.persons = top[PERSON_K - 1] if len(top) >= PERSON_K else 0
        self.max_persons = max(self.max_persons, self.persons)

    def all_ok(self, now):
        """방문 최대 인원 전원이 등록자로 확인됐고, 최근 모르는 얼굴도 없음."""
        return (self.max_persons > 0 and len(self.known) >= self.max_persons
                and not self.unknown_recent(now))

    def update_faces(self, now, frame, boxes):
        if now - self.last_face_check < FACE_EVERY_S:
            return
        self.last_face_check = now
        self.faces = faces_in_person_boxes(sv._face, frame, boxes)
        for r in self.faces:
            if r["status"] == "registered":
                self.face_hits[r["name"]] += 1
                if self.face_hits[r["name"]] >= FACE_CONFIRM:
                    self.known[r["name"]] = now
            elif r["status"] == "unknown":
                self.unknown_times.append(now)

    # 메시지 ---------------------------------------------
    def crowd_text(self, final=False):
        """'👥 2명 · 등록자 jua · 미확인 1명'"""
        n, names = self.max_persons, sorted(self.known)
        parts = [f"👥 {'최대 ' if final and n > 1 else ''}{n}명"]
        if names:
            parts.append("등록자 " + ", ".join(names))
        if n > len(names):
            parts.append(f"미확인 {n - len(names)}명")
        return " · ".join(parts)

    def start_time(self, now):
        return self.visit_start or self.approach_at or now

    def span_text(self, now):
        start, end = self.start_time(now), self.last_seen or now
        return f"⏱ {fmt_clock(start)} ~ {fmt_clock(end)} ({fmt_dur(end - start)})"

    def photo_count(self):
        if not self.visit_dir or not os.path.isdir(self.visit_dir):
            return 0
        return sum(1 for f in os.listdir(self.visit_dir) if f.endswith(".jpg"))

    def quiet(self):
        """등록자가 이번 방문에 확인됐으면 미확인 관련 알림(👤 🚨 🔔 ℹ️)은 방문당 1번만.
        (얼굴이 가려져 등록자가 미확인으로 바뀌어도 알림이 계속 오지 않게)"""
        return bool(self.known) and self.unknown_msgs >= 1

    def collect_reasons(self, now):
        # 위험물은 경보로 올린 것만 (등록자 + 위험물은 떠날 때 요약에만)
        r = super().collect_reasons(now)
        # 두드림: 1회만 있어도 경고 (기본 규칙은 10초 안에 3회)
        if self.state in (State.WATCH, State.ALERT) and self.ev_total["knock"]:
            r["knock"] = f"두드림 {self.ev_total['knock']}회"
        for k in list(r):
            if k.startswith("danger_") and k[7:] not in self.danger_alarm:
                del r[k]
        return r

    def to_evidence(self):
        """임시 사진 폴더 -> 증거 폴더 (경고를 보낸 방문만 보관)."""
        if self.visit_dir.startswith(sv.EVIDENCE_DIR):
            return
        dst = os.path.join(sv.EVIDENCE_DIR, os.path.basename(self.visit_dir))
        os.makedirs(sv.EVIDENCE_DIR, exist_ok=True)
        if os.path.isdir(self.visit_dir):
            shutil.move(self.visit_dir, dst)
        self.visit_dir = dst

    def raise_alert(self, reasons, now, img):
        """🚨 첫 경고 (방문당 1번, 사진 + 스피커)."""
        self.to_evidence()
        self.state = State.ALERT
        path = self.save(img, now)
        start = self.start_time(now)
        lines = ["🚨 확인되지 않은 방문자",
                 self.crowd_text(),
                 f"⏱ {fmt_clock(start)} 도착 · {fmt_dur(now - start)}째",
                 "📋 감지 내용"]
        lines += [f"  • ⚠️ {sv.DANGER[k]} 탐지" for k in sorted(self.danger_alarm)]
        lines += [f"  • {EV_LABEL[k]} {self.ev_total[k]}회" for k in EV_LABEL if self.ev_total[k]]
        if "loiter" in reasons:
            lines.append(f"  • {reasons['loiter']}")
        if self.quiet():
            print("[알림] 등록자 포함 방문 -> 🚨 경고 생략 (미확인 알림은 1번만)")
        else:
            notify("\n".join(lines), path, kind="alert", speech=ALERT_SPEECH)
            self.unknown_msgs += 1
        self.alerted = True
        self.sent |= set(reasons)
        self.ev_window.clear()
        self.last_alert = now
        self.next_tick = now + UPDATE_EVERY_S

    def send_update(self, reasons, now, img):
        """🔔 추가 알림: 5초 간격 고정, 그 사이 새로 생긴 것만."""
        new = [f"  • ⚠️ {reasons[k]}" for k in reasons if k.startswith("danger_") and k not in self.sent]
        new += [f"  • {EV_LABEL[k]} +{self.ev_window[k]}" for k in EV_LABEL if self.ev_window[k]]
        if "loiter" in reasons and "loiter" not in self.sent:
            new.append(f"  • {reasons['loiter']}")
        if not new:
            return
        path = self.save(img, now)
        lines = [f"🔔 방문자 활동 추가 · {fmt_dur(now - self.start_time(now))}째",
                 self.crowd_text(),
                 "🆕 최근 5초"] + new
        total = counts_text(self.ev_total)
        if total:
            lines.append(f"📊 누적: {total}")
        if self.quiet():
            print("[알림] 등록자 포함 방문 -> 🔔 추가 알림 생략")
        else:
            notify("\n".join(lines), path, kind="alert")
            self.unknown_msgs += 1
        self.sent |= set(reasons)
        self.ev_window.clear()
        self.last_alert = now

    def send_leave_unknown(self, now):
        lines = ["✅ 방문자가 떠났습니다", self.crowd_text(final=True), self.span_text(now)]
        total = counts_text(self.ev_total)
        if total:
            lines.append(f"📊 누적: {total}")
        if self.danger_alarm:
            lines.append("⚠️ 위험물: " + ", ".join(sv.DANGER[k] for k in sorted(self.danger_alarm)))
        lines.append(f"📁 증거 사진 {self.photo_count()}장 보관 ({os.path.basename(self.visit_dir)})")
        notify("\n".join(lines))

    def send_leave_known(self, now):
        """👋 등록자 방문 기록: 떠날 때 한 번에. 경고도 없었고 아무 일도 없었으면 생략."""
        dangers = sorted(self.danger_seen)
        if not self.ev_total and not dangers and not self.alerted:
            print("[카메라] 등록자 떠남 (특이사항 없음, 알림 생략)")
            return
        lines = [f"👋 {', '.join(sorted(self.known))}님 방문 기록",
                 self.crowd_text(final=True), self.span_text(now)]
        lines += [f"  • {EV_LABEL[k]} {self.ev_total[k]}회" for k in EV_LABEL if self.ev_total[k]]
        lines += [f"  • ⚠️ {sv.DANGER[k]} 감지" + (" (사진 첨부)" if self.danger_photo else "")
                  for k in dangers]
        if self.alerted:
            lines.append(f"📁 경고 때 사진 {self.photo_count()}장 보관 ({os.path.basename(self.visit_dir)})")
        notify("\n".join(lines), self.danger_photo)

    def send_no_person(self, now):
        """카메라에 사람은 안 잡혔지만 센서는 반응한 방문."""
        if not self.ev_total:
            return
        start = self.approach_at or now
        notify("\n".join(["📟 문 앞 활동 감지 (카메라에 사람은 안 보임)",
                          f"⏱ {fmt_clock(start)} ~ {fmt_clock(now)}",
                          f"📊 {counts_text(self.ev_total)}"]))

    def drop_tmp_photos(self):
        if self.visit_dir and self.visit_dir.startswith(sv.TMP_DIR) and os.path.isdir(self.visit_dir):
            shutil.rmtree(self.visit_dir)

    # 판정 전환 ------------------------------------------
    def to_known(self, now):
        """등록자 방문으로 (처음 판정 또는 경고 뒤 정정)."""
        names = ", ".join(sorted(self.known))
        if self.alerted:
            self.downgraded = True
            if self.quiet():
                # 미확인 알림을 이미 1번 보냄: ℹ️ 정정 대신 아래 🏠 도착 알림으로 알려줌
                print(f"[알림] 등록자 {names} 확인 -> ℹ️ 정정 알림 생략")
            else:
                notify(f"ℹ️ 확인 결과 등록자 {names}님이었습니다\n{self.crowd_text()}\n"
                       "이후 활동은 떠날 때 한 번에 보내드릴게요.")
                self.unknown_msgs += 1
                self.greeted |= set(self.known)
        elif self.state == State.WATCH:
            self.drop_tmp_photos()        # 경고 전이면 감시 사진은 필요 없음
        self.mode = "known"
        self.state = State.APPROACH
        self.person_at = None
        print(f"[판정] 등록자 방문 ({names})")

    def to_unknown(self, now):
        """미확인 인물 포함 방문으로. 이미 경고를 보낸 방문이면 첫 경고 없이 추가 알림으로 이어감."""
        self.mode = "unknown"
        self.visit_start = self.visit_start or self.approach_at or now   # 체류 시간은 도착부터
        self.all_ok_since = None
        if self.alerted:
            self.state = State.ALERT
            self.next_tick = max(self.next_tick, now)
        else:
            self.state = State.WATCH
        print(f"[판정] 미확인 인물 ({self.crowd_text()}) -> 사진 저장 시작")
        # 👤 보이자마자 1번 (등록자 도착 알림처럼). 등록자가 이미 확인된 방문이면 이것도 1번 규칙을 따름
        if not self.unknown_noticed:
            self.unknown_noticed = True
            if not self.quiet():
                notify(f"👤 미확인 인물 감지\n{self.crowd_text()}\n"
                       f"⏱ {fmt_clock(self.approach_at or now)}")
                self.unknown_msgs += 1

    # 매 프레임 ------------------------------------------
    def step_vision(self, now, frame, dets, annotate, faces=()):
        if self.cam_start is None:
            self.cam_start = now
        names = [d[0] for d in dets]
        boxes = [d[2] for d in dets if d[0] == "person"]
        person_ok = self.v_person.push(bool(boxes))
        self.count_persons(len(boxes))
        if boxes:
            self.last_seen = now
            self.update_faces(now, frame, boxes)

        # 위험물: 카메라가 켜진 직후(노출 조정·흔들림)는 무시, 이후 최근 DANGER_N 프레임 중 DANGER_K번 이상
        warm = now - self.cam_start < DANGER_WARMUP_S
        for k in sv.DANGER:
            self.danger_hist[k].append(k in names and not warm)
            if sum(self.danger_hist[k]) >= DANGER_K and k not in self.danger_seen:
                self.danger_seen.add(k)
                print(f"[위험물] {sv.DANGER[k]} 확정")

        ok = self.all_ok(now)

        # 판정 ----------------------------------------------------------
        if self.mode in (None, "known"):
            if ok:
                self.person_at = None
                if self.mode is None:
                    self.to_known(now)
                new = sorted(n for n in self.known if n not in self.greeted)
                if new:
                    self.greeted |= set(new)
                    who = ", ".join(new)
                    notify(f"🏠 {who}님이 도착했습니다\n{self.crowd_text()}\n"
                           f"⏱ {fmt_clock(self.approach_at or now)}",
                           speech=f"{who}님, 어서 오세요.")
            elif person_ok:
                # 확인 안 된 사람이 있음: 모르는 얼굴이면 바로, 얼굴이 안 보이면 FACE_TRY_S 기다림
                if self.person_at is None:
                    self.person_at = now
                if self.unknown_recent(now) or now - self.person_at >= FACE_TRY_S:
                    self.to_unknown(now)
            elif self.mode is None and now - max(self.approach_at or now, self.last_seen or 0) >= NO_PERSON_END_S:
                print(f"[카메라] 사람이 {NO_PERSON_END_S:.0f}초 동안 안 보임 (처음부터 없음)")
                self.send_no_person(now)
                self.finish(keep=False)
                return
        elif self.mode == "unknown":
            # 미확인 -> 등록자: 최대 인원 전원이 KNOWN_CONFIRM_S 동안 계속 확인될 때만, 경고 뒤에는 한 번만
            if ok and not (self.alerted and self.downgraded):
                self.all_ok_since = self.all_ok_since or now
                if now - self.all_ok_since >= KNOWN_CONFIRM_S:
                    self.to_known(now)
            else:
                self.all_ok_since = None

        if self.mode == "known" and self.danger_seen and self.danger_photo is None:
            self.danger_photo = self.save_to(NOTICE_DIR, annotate(), now)

        # 미확인 인물 포함: 사진 저장, 첫 경고 / 5초 간격 추가 알림 --------
        if self.state in (State.WATCH, State.ALERT):
            self.danger_alarm |= self.danger_seen
            if now - self.last_snap >= sv.SNAP_INTERVAL_S:
                self.save(annotate(), now)
                self.last_snap = now

            reasons = self.collect_reasons(now)
            if self.state == State.WATCH:
                if reasons:
                    self.raise_alert(reasons, now, annotate())
            elif now >= self.next_tick:
                self.send_update(reasons, now, annotate())
                while self.next_tick <= now:
                    self.next_tick += UPDATE_EVERY_S

        # 떠남 ----------------------------------------------------------
        # 감시 모드에서는 초음파가 꺼져 있으므로 카메라만 봄: 사람이 NO_PERSON_END_S 동안 안 보이면 끝
        gone = now - (self.last_seen or self.approach_at or now) >= NO_PERSON_END_S
        if self.mode == "known" and gone:
            self.send_leave_known(now)
            self.finish(keep=False)
            return
        if self.mode == "unknown" and gone:
            if self.known:
                # 등록자가 있던 방문: 🚨/✅ 대신 👋 방문 기록 1번 (센서 횟수 포함)
                self.send_leave_known(now)
                self.finish(keep=self.alerted)
            elif self.alerted:
                self.send_leave_unknown(now)
                self.finish(keep=True)
            else:
                print("[카메라] 미확인 인물 떠남 (아무것도 안 함) -> 임시 사진 삭제")
                notify("\n".join(["🚶 미확인 인물이 아무것도 하지 않고 떠났습니다",
                                  self.crowd_text(final=True), self.span_text(now)]))
                self.finish(keep=False)

    def finish(self, keep):
        super().finish(keep)
        sensor_visit(False)       # P2: 가속도·버튼 끄고 초음파 다시 켬

    def save_to(self, folder, img, now):
        folder = os.path.join(folder, time.strftime("%Y%m%d", time.localtime(now)))
        os.makedirs(folder, exist_ok=True)
        path = os.path.join(folder, time.strftime("%H%M%S", time.localtime(now)) + ".jpg")
        cv2.imwrite(path, img)
        return path


# ───────────── 메인 루프 ─────────────
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--usb", type=int, default=None, help="USB 카메라 번호 (기본: Pi 카메라)")
    ap.add_argument("--always-near", action="store_true", help="초음파 없이 항상 가까이 있다고 가정")
    ap.add_argument("--headless", action="store_true", help="화면 없이 실행")
    ap.add_argument("--model", default=sv.MODEL_DIR, help="기본 YOLO 모델 폴더 (사람 + 식칼 등 COCO)")
    ap.add_argument("--danger-model", default=DANGER_MODEL,
                    help="파인튜닝 위험물 모델 폴더 (cutter, scissors). 'none'이면 사용 안 함")
    args = ap.parse_args()
    show = not args.headless

    # SIGINT/SIGTERM 모두 정상 종료(카메라 정리) - 백그라운드 실행이나 C 부모 프로세스에서 종료할 때도
    stopping = []
    def _stop(signo, frame):
        if stopping:          # Ctrl+C와 부모(P1)의 종료 신호가 겹쳐 와도 정리 중에는 무시
            return
        stopping.append(signo)
        raise KeyboardInterrupt
    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    sv._face = load_face()
    q = queue.Queue()
    sv.start_event_listener(q)
    def find_dir(name):
        return next((os.path.join(d, name) for d in SEARCH_DIRS
                     if os.path.isdir(os.path.join(d, name))), None)
    model_dir = find_dir(args.model) or args.model
    danger_dir = None if args.danger_model.lower() == "none" else find_dir(args.danger_model)
    if args.danger_model.lower() != "none" and danger_dir is None:
        print("[카메라] 위험물 모델 없음 -> 기본 모델만 사용:", args.danger_model)
    det = CamDetector(model_dir, danger_dir)
    if VERBOSE:
        print("[YOLO] 기본 모델:", model_dir)
    if danger_dir:
        if VERBOSE:
            print("[YOLO] 위험물 모델:", danger_dir, "->", ", ".join(sorted(det.danger_names)),
                  f"(기준 {DANGER_MODEL_CONF})")
    door = SafeDoorCam(args.always_near)
    print("[카메라] 준비 완료 (감시 시작 때 켜짐)")
    live = LiveStream(notify)   # 텔레그램 /live -> 휴대폰 실시간 보기 (live_stream.py)

    cam, idle_since = None, time.time()
    visit_beat = 0.0
    idle_view = None
    prev, last, fps = door.state, time.time(), 0.0
    try:
        while True:
            now = time.time()
            while True:
                try:
                    ev = q.get_nowait()
                    if not live.handle_event(ev, now):   # /live 요청은 판단 로직으로 안 넘김
                        door.on_event(ev, now)
                except queue.Empty:
                    break

            if door.state == State.IDLE:
                door.step_idle(now)
            elif now - visit_beat >= 1.0:
                sensor_visit(True)    # P2: 판단 중 (카메라 살아 있음)
                visit_beat = now
            if door.state != prev:
                if VERBOSE:
                    print("[상태]", prev.value, "->", door.state.value)
                prev = door.state

            # 대기 중 실시간 보기: 판단 없이 카메라 화면만 휴대폰으로
            if door.state == State.IDLE and live.active(now):
                idle_since = now
                if cam is None:
                    cam = sv.Camera(args.usb)
                    print("[카메라] 켜짐 (실시간 보기)")
                frame = cam.read()
                if frame is not None:
                    live.push(frame, now)
                    if show:
                        cv2.imshow("SafeDoor", frame)
                if show:
                    if cv2.waitKey(30) & 0xFF == ord("q"):
                        break
                else:
                    time.sleep(0.03)
                continue

            # 대기: 카메라 끄고 기다림
            if door.state == State.IDLE:
                if cam is not None and now - idle_since >= CAMERA_OFF_S:
                    close_camera(cam)
                    cam = None
                    print("[카메라] 꺼짐 (대기)")
                if cam is None:
                    if show:
                        if idle_view is None:
                            idle_view = np.zeros((480, 640, 3), np.uint8)
                            cv2.putText(idle_view, "IDLE - camera off", (150, 240),
                                        cv2.FONT_HERSHEY_SIMPLEX, 1.0, (200, 200, 200), 2)
                        cv2.imshow("SafeDoor", idle_view)
                        if cv2.waitKey(50) & 0xFF == ord("q"):
                            break
                    else:
                        time.sleep(0.05)
                    continue
            else:
                idle_since = now
                if cam is None:
                    cam = sv.Camera(args.usb)
                    print("[카메라] 켜짐")

            frame = cam.read()
            if frame is None:
                time.sleep(0.01)
                continue
            dets, annotate = det(frame)
            img = annotate().copy()
            if door.state != State.IDLE:
                door.step_vision(now, frame, dets, lambda: img)
            sv.draw_faces(img, door.faces)
            if live.active(now):
                live.push(img, now)       # 판단 중이면 YOLO 박스가 그려진 화면

            t = time.time()
            cur = 1.0 / max(t - last, 1e-6)
            fps = cur if fps == 0 else fps * 0.9 + cur * 0.1
            last = t

            if show:
                view = sv.draw_overlay(img.copy(), door, fps, now)
                known = door.active_known(now)
                cv2.putText(view, "KNOWN " + (",".join(known) if known else "-"), (10, view.shape[0] - 12),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 255, 0), 2)
                cv2.imshow("SafeDoor", view)
                if cv2.waitKey(1) & 0xFF == ord("q"):
                    break
    except KeyboardInterrupt:
        pass
    finally:
        live.close()
        if cam is not None:
            close_camera(cam)
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
