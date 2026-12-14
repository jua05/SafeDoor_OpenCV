#ifndef SAFEDOOR_CONFIG_H
#define SAFEDOOR_CONFIG_H

/* Raspberry Pi 5 / Debian 13 / libgpiod 2.x */
#define I2C_DEVICE_PATH       "/dev/i2c-1"
#define GPIO_CHIP_PATH        "/dev/gpiochip0"

/* ADXL345 I2C addresses (SDO=GND -> 0x53, SDO=3.3V -> 0x1D) */
#define ADXL_HANDLE_ADDR      0x53
#define ADXL_DOOR_ADDR        0x1D
#define ADXL_SCALE_G_PER_LSB  0.0039
#define ADXL_ODR_REGISTER     0x0A  /* 100 Hz */
#define SENSOR_LOOP_PERIOD_NS 10000000ULL /* 100 Hz host polling target */

/* Raspberry Pi 5 GPIO line offsets (BCM GPIO numbers) */
#define GPIO_HCSR04_TRIG      23
#define GPIO_HCSR04_ECHO      24
#define GPIO_BUTTON           17

/* HC-SR04: ECHO MUST go through a resistor voltage divider before GPIO24. */
#define ULTRASONIC_TRIGGER_INTERVAL_NS 70000000ULL /* >= 60 ms between triggers */
#define ULTRASONIC_ECHO_TIMEOUT_NS     40000000ULL
#define ULTRASONIC_NEAR_CM             50.0 /* 접근 거리 (책상·바닥 반사로 80~90 cm가 잡혀서 100 -> 50) */
#define ULTRASONIC_CLEAR_CM            60.0 /* hysteresis to avoid boundary chatter */
#define ULTRASONIC_DWELL_NS            3000000000ULL /* 3 s within 1 m -> 감시 모드 (초음파 OFF, 나머지 ON) */
#define ULTRASONIC_GRACE_NS            1000000000ULL /* missed/far readings up to 1 s keep the 3-s count */

/* 감시 모드 종료: the camera (safedoor_camera.py) ends the visit after 10 s without a person
 * and tells P2 over UDP. P2 then turns the sensors off and the ultrasonic sensor back on. */
#define SENSOR_CONTROL_UDP_PORT        5007
#define VISIT_HEARTBEAT_TIMEOUT_NS     20000000000ULL /* camera silent 20 s -> end anyway (Python crashed) */
#define ULTRASONIC_MIN_CM              2.0
#define ULTRASONIC_MAX_CM              400.0

/* Button: external 10 kOhm pull-up to 3.3 V; button connects GPIO17 to GND.
 * The internal pull-up is also enabled (loose external resistor -> no floating input).
 * Active-low input.
 */
#define BUTTON_DEBOUNCE_NS             50000000ULL /* 50 ms */

/* Knock detector initial tuning values - NOT FINAL; tune on the real door. */
#define KNOCK_FILTER_ALPHA             0.08
#define KNOCK_THRESHOLD_G              0.25
#define KNOCK_STRONG_THRESHOLD_G       0.70
#define KNOCK_RELEASE_THRESHOLD_G      0.10
#define KNOCK_QUIET_TIME_NS            40000000ULL /* 40 ms */
#define KNOCK_REFRACTORY_NS            180000000ULL /* 180 ms */
#define KNOCK_MAX_EVENT_NS             600000000ULL /* safety close after 600 ms */
#define KNOCK_REPEAT_WINDOW_NS         1200000000ULL /* 1.2 s */
#define KNOCK_REPEAT_COUNT             3

/* Handle rotation detector initial tuning values - NOT FINAL. */
#define ROTATION_FILTER_ALPHA          0.05
#define ROTATION_THRESHOLD_DEG         20.0 /* tilt change from the reference taken when 감시 starts */
#define ROTATION_REARM_DEG             10.0 /* back under this -> the next turn can be counted */
/* A still sensor reads ~1 g. Samples far from 1 g are bad reads (I2C corruption) or shocks
 * and are not used for the handle angle. */
#define ROTATION_VALID_MIN_G           0.80
#define ROTATION_VALID_MAX_G           1.20
#define ROTATION_COOLDOWN_NS           1000000000ULL /* 1 s */

/* Event queue and log */
#define SYSV_QUEUE_PERMISSIONS         0600
#define SENSOR_TO_DECISION_MTYPE       1L
#define DECISION_TO_LOGGER_MTYPE       2L
#define LOG_FILE_PATH                 "sensor_log.txt"

/* P1 Vision: runs safedoor_camera.py (YOLO + face recognition) and relays events by UDP.
 * Paths are relative to SafeDoor_project (run ./safedoor there);
 * override with SAFEDOOR_PYTHON / SAFEDOOR_VISION_SCRIPT environment variables.
 */
#define DECISION_TO_VISION_MTYPE       3L
#define VISION_PYTHON                 "../venv_py/bin/python"
#define VISION_SCRIPT                 "safedoor_camera.py"
#define VISION_UDP_HOST               "127.0.0.1"
#define VISION_UDP_PORT               5005
#define VISION_RESTART_DELAY_SEC      5

/* Face registration from Telegram (P4): photos -> registration_photos/<name>/, features -> face_db/ */
#define FACE_DIR                      "../SafeDoor_OpenCV"
#define FACE_PYTHON                   VISION_PYTHON
#define FACE_REGISTER_TIMEOUT_SEC     120
#define FACE_PHOTO_MAX_BYTES          (20L * 1024L * 1024L) /* Telegram bot download limit */

/* Camera (Python) alerts -> P4: UDP JSON {"kind","text","photo","speech"} */
#define VISION_ALERT_UDP_PORT         5006

/* 1 = P4 also sends the old 5-second sensor summary to Telegram.
 * 0 = only the camera's visit-based messages are sent (sensor events are still logged
 *     and still reach the camera through P1, which includes them in its messages). */
#define TELEGRAM_SENSOR_SUMMARY       0

/* P4 thread B (음성): text-to-speech command, played on the default audio output
 * (set the Bluetooth speaker as default). Runs as: TTS_PROGRAM TTS_ARGS "<sentence>"
 * tts_say.sh: edge-tts ko-KR-InJoonNeural (male, needs internet; ../venv_py/bin/pip install edge-tts)
 *             -> fallback espeak-ng (sudo apt install -y espeak-ng) */
#define TTS_PROGRAM                   "./tts_say.sh"   /* male voice: edge-tts, fallback espeak-ng */
#define TTS_ARGS                      "--"
#define TTS_TIMEOUT_SEC               30

/* Telegram /say: longest sentence accepted */
#define PHONE_SAY_MAX_CHARS           500 /* bytes (~160 Korean characters; thread B job holds 512) */

/* Telegram /live: camera live view (served by safedoor_camera.py / live_stream.py) */
#define LIVE_HTTP_PORT                8080

#endif
