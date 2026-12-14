safedoor 탐지 모델 (YOLO11n, ncnn, 입력 320)
클래스: 0 cutter / 1 scissors / 2 person

[라즈베리 파이 설치]
  python3 -m venv ~/yolo-env
  source ~/yolo-env/bin/activate
  pip install ultralytics ncnn

[실행]
  unzip safedoor_pi.zip
  cd pi_deploy
  python detect.py            # 화면 표시, q로 종료
  python detect.py --nogui    # 화면 없이 (SSH 접속 시)

파일
  best_ncnn_model/  모델 (폴더째 있어야 함)
  detect.py         실행 스크립트
