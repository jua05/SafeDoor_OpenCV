# SafeDoor 얼굴 탐지 시작하기

윈도우 노트북에서 YuNet으로 얼굴 위치와 특징점 5개를 표시합니다.
현재 단계는 얼굴 탐지이며, 등록자 비교(SFace)는 아직 포함하지 않습니다.

## 최초 준비

Python 3.11 또는 3.12를 설치하고 이 폴더에서 PowerShell을 엽니다.

```powershell
powershell -ExecutionPolicy Bypass -File .\setup.ps1
```

프로젝트 전용 가상환경에 OpenCV·NumPy를 설치하고 OpenCV Zoo의 YuNet 모델을 다운로드합니다.
위 ExecutionPolicy 옵션은 해당 PowerShell 실행에만 적용됩니다.

## 웹캠 실행

```powershell
.\.venv\Scripts\python.exe detect_face.py
```

영상 창에서 Q 또는 Esc로 종료합니다. 카메라가 열리지 않으면 다른 카메라 앱을 종료하고
Windows의 카메라 권한을 확인하거나 `--camera 1`을 붙여 실행합니다.

## 사진 실행

본인 얼굴이 보이는 사진을 이 폴더에 test.jpg로 넣습니다.

```powershell
.\.venv\Scripts\python.exe detect_face.py --image test.jpg
```

사진 창에서 아무 키나 누르면 종료합니다. 한글 사진 경로도 지원합니다.
화면의 Detect 시간은 얼굴 탐지 호출만 측정하며 카메라 준비·전체 시스템 지연을 포함하지 않습니다.

모델 출처: https://github.com/opencv/opencv_zoo/tree/main/models/face_detection_yunet
