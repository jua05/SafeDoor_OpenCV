#!/bin/sh
# SafeDoor 스피커 음성 (P4 스레드 B가 실행): ./tts_say.sh -- "말할 문장"
# 기본 오디오 출력(블루투스 스피커를 기본으로 지정)으로 재생한다.
#   1) edge-tts 남자 음성 (ko-KR-InJoonNeural, 인터넷 필요)  설치: ../venv_py/bin/pip install edge-tts
#   2) 없거나 실패하면 espeak-ng 남자 음성                      설치: sudo apt install -y espeak-ng
# 종료 코드 127 = 음성 프로그램이 하나도 없음
[ "$1" = "--" ] && shift
TEXT="$1"
[ -n "$TEXT" ] || exit 0

DIR=$(cd "$(dirname "$0")" && pwd)
PY="${SAFEDOOR_PYTHON:-$DIR/../venv_py/bin/python}"
VOICE="${SAFEDOOR_TTS_VOICE:-ko-KR-InJoonNeural}"
VOLUME="${SAFEDOOR_TTS_VOLUME:-30}"   # 음성 크기 0~100 (스피커 전체 볼륨과 별개)

if [ -x "$PY" ] && "$PY" -c "import edge_tts" 2>/dev/null && command -v ffplay >/dev/null; then
    TMP=$(mktemp /tmp/safedoor_tts.XXXXXX.mp3)
    trap 'rm -f "$TMP"' EXIT
    if "$PY" -m edge_tts --voice "$VOICE" --text "$TEXT" --write-media "$TMP" >/dev/null 2>&1 && [ -s "$TMP" ]; then
        ffplay -nodisp -autoexit -loglevel error -volume "$VOLUME" "$TMP" </dev/null
        exit $?
    fi
    echo "[TTS] edge-tts 실패 (인터넷 확인) -> espeak-ng 사용" >&2
fi

if command -v espeak-ng >/dev/null; then
    espeak-ng -v ko+m3 -s 150 -a $((VOLUME * 2)) "$TEXT"   # -a: 0~200
    exit $?
fi
exit 127
