# SafeDoor 입력 센서 + Telegram 통합 프로젝트 (C언어)

## 1. 개발 환경

- Raspberry Pi 5 Model B Rev 1.0
- Debian GNU/Linux 13 (Trixie)
- GCC 14.x
- libgpiod 2.x (GPIO 제어)
- libcurl (Telegram Bot API HTTPS 통신)
- json-c (Telegram 응답 JSON 파싱)
- I2C bus: `/dev/i2c-1`

## 2. 프로세스 구조

프로젝트는 멀티프로세싱 중심이며 OS 프로세스는 P1~P4로 구성합니다.

- **P1 Vision**: `vision_process.c`가 같은 폴더의 `safedoor_camera.py`(YOLO 사람·위험물 + 얼굴 인식)를 자식 프로세스로 실행하고, P3 이벤트를 UDP `127.0.0.1:5005`로 전달합니다.
- **P2 Sensor**: `sensor_process.c`에서 ADXL345 2개, HC-SR04, 버튼을 감시합니다.
- **P3 Decision**: `decision_process.c`에서 센서 이벤트를 판단합니다.
- **P4 Logger/Telegram**: `logger_process.c`에서 TXT 저장, Telegram 알림 송신을 처리합니다. Telegram 수신용 스레드 하나가 long polling으로 메시지를 기다립니다.

P2 -> P3 -> P4 이벤트 전달은 **System V Message Queue**를 사용합니다. P4 안의 Telegram 송수신 잠금은 `pthread_mutex`로 보호합니다.
P3 -> P1 도 같은 Message Queue(mtype 3)를 사용하고, P1이 Python 카메라 프로그램에 UDP JSON으로 넘깁니다.

### 카메라 연동 (P1)

| P3 이벤트 | Python에 전달 | 동작 |
|---|---|---|
| 초음파 50cm/1.5초 접근 (`EVENT_PRESENCE_ON`) = 감시 시작 | `{"type":"presence","value":1}` | 카메라 켜고 얼굴 인식·판단 시작 (P2는 초음파 끄고 가속도·버튼 켬) |
| 감시 종료 (`EVENT_PRESENCE_OFF`) | `{"type":"presence","value":0}` | 대기, 3초 후 카메라 끔 |
| 문고리 회전 | `{"type":"handle"}` | 모르는 사람일 때 경보 사유 |
| 노크 / 강한 노크 | `{"type":"knock"}` | 모르는 사람일 때 1회로 경보 사유 |
| 버튼 | `{"type":"keypad"}` | 모르는 사람일 때 경보 사유 |

- 감시 종료는 카메라가 정합니다. 사람이 10초 동안 안 보이면 Python이 UDP 5007로 P2에 `{"type":"visit","value":0}`을 보내고, P2가 감시를 끝내 초음파를 다시 켭니다. Python은 판단 중 1초마다 `value:1`을 보내고, 20초 동안 안 오면 P2가 스스로 감시를 끝냅니다.
- 문고리·노크·버튼 이벤트는 감시 모드에서만 전달됩니다.
- YOLO는 모델 두 개를 같이 씁니다. 사람·식칼은 기본 모델(`../yolo26n_ncnn_model`), 커터칼·가위는 파인튜닝 모델(`pi_deploy/best_ncnn_model`, 기준 0.75)이 담당합니다. 파인튜닝 모델은 사람 인식이 약해서 사람 판단에는 쓰지 않습니다. 기준값은 `safedoor_camera.py`의 `DANGER_MODEL_CONF`에서 바꿉니다.
- Python 경로는 `config.h`의 `VISION_PYTHON`(`../venv_py/bin/python`), `VISION_SCRIPT`(`safedoor_camera.py`)입니다. 반드시 `SafeDoor_project` 폴더에서 `./safedoor`를 실행하세요.
- 모니터가 있으면(`DISPLAY` 설정) 카메라 화면 창이 뜨고, SSH 접속 등 화면이 없으면 자동으로 headless로 실행됩니다.
- Python이 비정상 종료되면 P1이 5초 뒤 다시 실행합니다.
- `safedoor_camera.py`를 단독으로 실행 중이면 UDP 5005 포트가 겹치므로 먼저 종료하세요.

## 3. Telegram 기능

첨부된 `safedoor_output.zip`의 Telegram 기능을 C언어로 옮긴 범위입니다.

- 가속도 이벤트(`EVENT_KNOCK`, `EVENT_STRONG_KNOCK`, `EVENT_REPEATED_KNOCK`, `EVENT_HANDLE_ROTATION`)가 P3에서 P4로 전달되면 Telegram 메시지를 보냅니다.
- 버튼 누름(`EVENT_BUTTON_PRESS`)이 P4로 전달되면 Telegram 메시지를 보냅니다.
- 텔레그램에서 등록된 `TELEGRAM_CHAT_ID`가 보낸 텍스트 메시지는 P4의 수신 스레드가 받아 라즈베리파이 터미널에 출력합니다.
- 다른 chat_id에서 온 메시지는 무시합니다.
- 앱 시작 전 쌓여 있던 이전 메시지는 초기화하고, 실행 후 새로 들어오는 메시지만 읽도록 합니다.
- 메시지 송신은 같은 채팅방에 1초보다 빠르게 몰리지 않도록 최소 1.1초 간격을 둡니다.
- Telegram 설정이 없거나 인터넷이 끊겨도 로컬 `sensor_log.txt` 기록은 계속 수행합니다.

현재 C 통합 프로젝트는 Telegram 텍스트 송수신만 포함합니다. 업로드된 Python 프로젝트의 사진 전송, TTS, Bluetooth 기능은 이 C 프로젝트에 포팅하지 않았습니다.

### .env 설정

`.env`에는 실제 Bot Token과 Chat ID가 들어가므로 ZIP에는 넣지 않았습니다. 기존 출력 프로젝트의 `.env`를 SafeDoor 프로젝트 폴더에 복사하세요.

두 폴더가 같은 위치에 있다면 SafeDoor 프로젝트 폴더에서:

```bash
cp ../safedoor_output/.env .env
chmod 600 .env
```

경로가 다르면 기존 `.env` 파일을 직접 `SafeDoor_project/.env`로 복사하세요. 기존 `.env`가 없다면 예시 파일을 복사하고 값을 입력하세요.

```bash
cp .env.example .env
nano .env
chmod 600 .env
```

`.env`의 필요한 항목:

```dotenv
TELEGRAM_TOKEN=실제_Bot_Token
TELEGRAM_CHAT_ID=실제_Chat_ID
```

`TELEGRAM_API_BASE`는 선택 항목이며 기본값은 `https://api.telegram.org`입니다. `SAFEDOOR_MOCK`은 기존 Python TTS 모듈용 설정으로, 이번 C 텍스트 Telegram 기능에서는 사용하지 않습니다.

**주의:** 실제 `.env`를 공개 저장소나 다른 사람에게 공유하지 마세요. Bot Token이 공개되었다면 BotFather에서 재발급하세요.

### Telegram 수신 조건

- Telegram 봇과 개인 대화에서 먼저 `/start`를 보내야 합니다.
- C 프로그램은 `.env`의 `TELEGRAM_CHAT_ID`와 일치하는 채팅의 텍스트만 출력합니다.
- `getUpdates` long polling과 webhook은 동시에 사용할 수 없습니다. 기존 봇에 webhook을 설정했다면 webhook을 해제해야 수신이 동작합니다.

## 3-0. P4 스레드 구성 (알림)

| 스레드 | 역할 |
|---|---|
| 메인 | 메시지 큐(P3 센서 이벤트) + UDP 5006(카메라 경고/안내) 수신 → `sensor_log.txt` 기록 → A·B 작업 큐에 전달 |
| 텔레그램 수신 | 휴대폰 명령, 얼굴 등록 사진 |
| 5초 요약 | 센서 이벤트(노크·문고리·버튼)를 5초 모아 한 번에 전송 (현재 `TELEGRAM_SENSOR_SUMMARY 0`으로 꺼 둠) |
| A: 알림/증거 (`alert_workers.c`) | 카메라 경고 문장 + 증거 사진 + 위험물 영상(`.mp4` → `sendVideo`)을 텔레그램으로 전송, 전송 완료 시각을 `~/safedoor/perf.log`에 기록 |
| B: 음성 (`alert_workers.c`) | 경고/인사 문장을 스피커로 차례대로 재생 (TTS) |

- 카메라 프로그램은 사진 저장을 끝낸 뒤 `evidence/`, `notice/` 경로만 보냅니다. 이 폴더는 지우지 않으므로 P4가 읽을 때 잠금이 필요 없습니다.
- A·B 작업 큐는 각각 mutex + 조건변수로 보호합니다. 작업을 꺼낼 때만 잠그고, 전송·재생 중에는 잠금을 잡지 않습니다. 스피커는 B만 사용합니다.
- 음성 재생에는 TTS 프로그램이 필요합니다: `sudo apt install -y espeak-ng` (명령은 `config.h`의 `TTS_PROGRAM`, `TTS_ARGS`). 설치돼 있지 않으면 문장만 터미널에 출력합니다.

## 3-1. 텔레그램으로 얼굴 등록

1. 봇에게 얼굴 사진을 보낼 때 **캡션에 이름**을 적습니다 (예: `jua`). 여러 장을 앨범으로 한 번에 보내면 첫 장에만 캡션을 달아도 됩니다.
   - 사진은 `../SafeDoor_OpenCV/registration_photos/<이름>/`에 저장되고 "jua 사진 저장 (3/5장)"으로 답장합니다.
2. 5장 이상 모이면 `/register 이름`을 보냅니다. 이미 있는 이름을 바꾸려면 `/register 이름 overwrite`를 씁니다.
   - `register_faces.py`로 `face_db/<이름>.npy`를 만들고, 실행 중인 카메라 프로그램이 **재시작 없이** 다시 읽습니다.
3. `/faces`: 등록된 얼굴과 이름별 사진 수 보기. `/help`: 사용법 보기

- 이름은 영어, 숫자, `_`, `-`만 쓸 수 있습니다 (최대 32자).
- 얼굴이 정확히 1명 나온 사진만 사용하고, 쓸 수 있는 사진이 5장 미만이면 등록하지 않습니다.
- `.env`의 `TELEGRAM_CHAT_ID` 채팅에서 온 사진과 명령만 처리합니다.

**공유 자원 보호 (등록 얼굴)**
- P4 안: `face_register.c`의 `face_mutex`(pthread)로 사진 저장과 등록이 동시에 돌지 않게 합니다.
- P4와 Python 사이 (다른 프로세스): `face_db/.lock` 파일에 `flock`을 겁니다. 등록할 때는 배타 잠금, Python이 얼굴 DB를 읽을 때는 공유 잠금입니다.
- 잠금 순서는 `face_mutex` → `flock`으로 고정합니다. 사진 다운로드와 텔레그램 답장 같은 네트워크 작업은 잠금 밖에서 해서 교착상태와 오래 기다리는 상황을 막습니다.

## 4. 배선

### ADXL345 두 개 (I2C 공통)

| Raspberry Pi 5 물리 핀 | 연결 |
|---|---|
| 1 (3.3V) | 두 센서 VCC, 두 센서 CS |
| 6 (GND) | 공통 GND, 0x53 센서 SDO |
| 3 (GPIO2/SDA1) | 두 센서 SDA |
| 5 (GPIO3/SCL1) | 두 센서 SCL |
| 1 (3.3V) | 0x1D 센서 SDO |

- 문고리 센서: SDO=GND, 주소 `0x53`
- 문 충격 센서: SDO=3.3V, 주소 `0x1D`
- 두 센서의 CS는 3.3V에 연결해 I2C 모드로 둡니다.
- ADXL345 모듈 기판의 전원 회로와 핀 라벨을 확인하세요. 칩의 I/O 전압은 3.3V를 넘으면 안 됩니다.

### HC-SR04

| Raspberry Pi 5 물리 핀 | HC-SR04 |
|---|---|
| 2 (5V) | VCC |
| 14 (GND) | GND |
| 16 (GPIO23) | TRIG |
| 18 (GPIO24) | ECHO 전압 분배 회로의 중간점 |

**ECHO를 GPIO24에 직접 연결하지 마세요.** 일반 HC-SR04 ECHO는 5V 신호일 수 있습니다. 권장 분압 예시는 ECHO--1kΩ--GPIO24 노드--1.5kΩ--GND입니다. 저항 실물 값을 확인한 뒤 전원을 넣으세요.

### 버튼 (외부 풀업)

| 연결 | 위치 |
|---|---|
| 3.3V | 물리 핀 1 |
| 10kΩ 저항 한쪽 | 3.3V |
| 10kΩ 저항 다른 쪽 / 신호 노드 | GPIO17, 물리 핀 11 |
| 버튼 한쪽 | GPIO17 신호 노드 |
| 버튼 반대쪽 | GND, 물리 핀 9 |

버튼을 누르지 않으면 HIGH, 누르면 LOW입니다. 외부 풀업 접촉이 헐거울 때 생기는 가짜 눌림을 막기 위해 Pi 내부 풀업도 함께 켭니다 (디바운스 50ms). 4핀 택트 스위치는 브레드보드 중앙 홈을 가로질러 놓고, 서로 반대편 접점에 GPIO 신호와 GND를 연결합니다.

## 5. 설치

라즈베리파이에서:

```bash
sudo apt update
sudo apt install -y build-essential pkg-config i2c-tools gpiod libgpiod-dev libcurl4-openssl-dev libjson-c-dev
```

현재 사용자가 `i2c`, `gpio` 그룹에 포함되어 있어야 합니다. 필요하면:

```bash
sudo usermod -aG i2c,gpio "$USER"
```

그룹 추가 후 로그아웃/로그인을 해야 적용됩니다.

설치 확인:

```bash
pkg-config --modversion libgpiod libcurl json-c
```

## 6. 빌드 및 실행

프로젝트 폴더에서:

```bash
make clean
make
./safedoor
```

종료: `Ctrl+C`

실행 파일은 `safedoor`입니다. 이벤트는 `sensor_log.txt`에 append 방식으로 저장합니다.

## 7. Telegram 동작 확인

1. `.env` 파일이 SafeDoor 프로젝트 폴더에 있는지 확인합니다.
2. `./safedoor`를 실행합니다.
3. 개발용 로그를 보려면 `SAFEDOOR_VERBOSE=1 ./safedoor`로 실행해 `[TELEGRAM] .env loaded`와 수신 스레드 시작 메시지를 확인합니다.
4. 초음파 50cm 안에 1.5초 서 있으면 `[감시 시작]`이 뜨고, 카메라가 판단해 Telegram에 👤 미확인 인물 감지 또는 🏠 도착 알림이 와야 합니다.
5. 감시 중 모르는 사람이 문고리·노크·버튼을 하면 🚨 경고가 와야 합니다.
6. Telegram에서 등록된 봇 채팅으로 텍스트를 보내면 라즈베리파이 터미널에 `[텔레그램 수신] 입력한 문장`이 출력됩니다.

Telegram이 설정되지 않았다는 메시지가 나와도 센서 감지와 TXT 로깅은 동작합니다. 토큰이나 채팅 ID를 코드에 직접 입력하지 마세요.

## 8. 현재 초기 임계값 (실험용)

모든 임계값은 `config.h`에 모아 두었습니다.

- 초음파 접근: 50cm 이내에서 1.5초 유지 (측정값을 놓치거나 멀리 찍혀도 1초까지 유지)
- 감시 종료: 카메라에 사람이 10초 동안 안 보이면 (카메라 응답이 20초 없으면 자동 종료). 데모용으로 현재 코드는 3초 (`NO_PERSON_END_S = 3.0`)
- 노크 변화량: 0.25g
- 강한 충격 변화량: 0.70g
- 노크 해제 기준: 0.10g
- 노크 quiet 시간: 40ms
- 노크 재감지 대기: 180ms
- 반복 노크: 1.2초 내 3회
- 문고리 기울기 변화: 20도, 재무장 10도 (0.8~1.2g 밖의 값은 무시)
- 버튼 디바운싱: 50ms

**중요:** 이 값들은 우드락 문에서 검증한 최종값이 아닙니다. 문 모형과 센서 장착 위치를 정한 다음 실측해서 조정해야 합니다.

## 9. 센서 판단의 한계

- ADXL345는 가속도만 측정합니다. 기울기 변화는 중력 방향의 변화로 추정하므로, 중력 방향과 나란한 축을 중심으로 하는 회전은 감지하지 못할 수 있습니다.
- 노크 지표는 물리적인 충격량(N·s)이 아니라 중력 성분을 저역통과로 추정한 뒤 뺀 동적 가속도 크기(g)입니다.
- 문 재료, 우드락 두께, 센서 고정 방법, 문틀 흔들림에 따라 임계값이 달라집니다. 실제 문에서 반복 실험이 필요합니다.
- HC-SR04는 사람과 물체를 구분하지 않습니다.
- Linux 사용자 공간 프로그램은 하드 실시간 시스템이 아닙니다. 센서 loop는 100Hz를 목표로 하지만 실제 샘플 간격은 시스템 부하에 따라 달라질 수 있습니다.
- 버튼, 문고리 회전, 노크는 감시 모드(초음파 50cm/1.5초 확정 뒤)에서만 이벤트로 보냅니다.
- 감시 모드에서는 초음파를 측정하지 않습니다. 떠남은 카메라로만 판단합니다.

## 10. 주요 파일

- `main.c`: P3 판단 프로세스를 실행하고 P1/P2/P4를 시작
- `sensor_process.c`: P2 센서 프로세스
- `sensor.c`, `sensor.h`: ADXL345 2개 및 HC-SR04
- `button.c`, `button.h`: GPIO17 버튼 및 디바운싱
- `decision_process.c`: 체류 조건 및 가속도 이벤트 판단
- `logger_process.c`, `logger.c`, `logger.h`: TXT 기록과 Telegram 송신 연결
- `telegram.c`, `telegram.h`: `.env` 읽기, Telegram 메시지 송신, long polling 수신, 얼굴 등록 사진·명령 처리
- `face_register.c`, `face_register.h`: 얼굴 등록 사진 저장, `register_faces.py` 실행, 얼굴 DB 잠금
- `alert_workers.c`, `alert_workers.h`: P4 스레드 A(텔레그램 경고·사진·영상), B(음성)
- `danger_video.py`: 미등록자 + 위험물 확정 시 5초 MP4 영상을 만들어 텔레그램으로 연속 전송 (ffmpeg H.264, 작업 스레드 1개)
- `perf_report.py`: 성능 측정 정리 (`~/safedoor/perf.log` + `sensor_log.txt` → 판별 정확도, 도착 알림 시간, 전송 시간, FPS)
- `ipc.c`, `ipc.h`, `event.h`: System V Message Queue 및 이벤트 구조
- `vision_process.c`: P1 - `safedoor_camera.py` 실행 및 이벤트 전달
- `config.h`: 핀 및 감지 임계값
- `.env.example`: Telegram 설정 예시 (실제 토큰 없음)

## 휴대폰 명령 (텔레그램)

| 명령 | 동작 |
|---|---|
| `/say 문장` | 스피커(블루투스)로 남자 음성으로 말함. P4 스레드 B가 `tts_say.sh` 실행 |
| `/live` | 카메라 실시간 보기 링크를 보냄 (같은 와이파이, 5분 뒤 자동 종료) |
| `/live off` | 실시간 보기 종료 |

- 흐름: 텔레그램 수신 스레드 -> `phone_commands.c`
  - `/say` -> UDP 5006 `{"kind":"say","speech":...}` -> P4 메인 -> 스레드 B (기존 음성 큐 그대로 사용)
  - `/live` -> UDP 5005 `{"type":"live"}` -> `safedoor_camera.py` 메인 루프 -> `live_stream.py` (HTTP 8080, MJPEG)
- 판단 로직(SafeDoorCam)은 바뀌지 않음. 실시간 보기 중 대기 상태면 YOLO 없이 화면만 보냄.
- 음성: `tts_say.sh` = edge-tts `ko-KR-InJoonNeural`(남자, 인터넷 필요) -> 없으면 espeak-ng 남자 음성
  - 설치: `../venv_py/bin/pip install edge-tts` 또는 `sudo apt install -y espeak-ng`
