"""Raspberry Pi: 카메라로 cutter / scissors / person 실시간 탐지

사용법:
    python detect.py                 # USB 카메라(0번), 화면 표시
    python detect.py --source 0 --conf 0.5 --nogui
"""
import argparse
import os

import cv2
from ultralytics import YOLO

HERE = os.path.dirname(os.path.abspath(__file__))

p = argparse.ArgumentParser()
p.add_argument("--source", default="0", help="카메라 번호 또는 영상/이미지 경로")
p.add_argument("--conf", type=float, default=0.5, help="신뢰도 기준 (높이면 오탐 감소)")
p.add_argument("--nogui", action="store_true", help="화면 없이 콘솔 출력만")
args = p.parse_args()

model = YOLO(os.path.join(HERE, "best_ncnn_model"), task="detect")
source = int(args.source) if args.source.isdigit() else args.source

for r in model.predict(source, imgsz=320, conf=args.conf, stream=True, verbose=False):
    found = [model.names[int(c)] for c in r.boxes.cls]
    if found:
        print(found)
    # 위험물 감지 시 동작은 여기에 추가 (예: 문 잠금, 부저)
    # if "cutter" in found or "scissors" in found: ...
    if not args.nogui:
        cv2.imshow("detect", r.plot())
        if cv2.waitKey(1) & 0xFF == ord("q"):
            break

cv2.destroyAllWindows()
