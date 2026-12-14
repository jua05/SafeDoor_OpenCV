#define _POSIX_C_SOURCE 200809L
#include "logger.h"
#include "config.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

const char *event_code_name(int code)
{
    switch (code) {
    case EVENT_PRESENCE_ON: return "접근 체류 조건 충족";
    case EVENT_PRESENCE_OFF: return "감지 구역 이탈";
    case EVENT_KNOCK: return "문 두드림 감지";
    case EVENT_STRONG_KNOCK: return "강한 문 충격 감지";
    case EVENT_REPEATED_KNOCK: return "반복 두드림 패턴 감지";
    case EVENT_HANDLE_ROTATION: return "문고리 기울기 변화 감지";
    case EVENT_BUTTON_PRESS: return "버튼 입력 감지";
    case EVENT_SENSOR_ERROR: return "센서 오류";
    default: return "알 수 없는 이벤트";
    }
}

const char *event_source_name(int source)
{
    switch (source) {
    case SOURCE_ULTRASONIC: return "HC-SR04";
    case SOURCE_HANDLE_ADXL345: return "ADXL345-문고리";
    case SOURCE_DOOR_ADXL345: return "ADXL345-문";
    case SOURCE_BUTTON: return "BUTTON";
    case SOURCE_VISION_PLACEHOLDER: return "VISION";
    default: return "SYSTEM";
    }
}

void logger_write_vision(const char *kind, const char *text, const char *photo)
{
    char timestamp[32];
    time_t now = time(NULL);
    struct tm local_time;
    FILE *fp;

    localtime_r(&now, &local_time);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &local_time);
    fp = fopen(LOG_FILE_PATH, "a");
    if (!fp) {
        perror("Open event log");
        return;
    }
    fprintf(fp, "[%s] VISION - %s | %s", timestamp,
            kind && strcmp(kind, "alert") == 0 ? "경보" : "안내", text ? text : "");
    if (photo && photo[0])
        fprintf(fp, " | 사진: %s", photo);
    fputc('\n', fp);
    fclose(fp);
}

void logger_write_event(const EventMessage *event)
{
    FILE *fp;
    time_t seconds;
    struct tm local_time;
    char timestamp[32];
    int milliseconds;

    if (!event)
        return;

    seconds = (time_t)event->realtime_sec;
    if (!localtime_r(&seconds, &local_time)) {
        snprintf(timestamp, sizeof(timestamp), "unknown-time");
    } else {
        strftime(timestamp, sizeof(timestamp),
                 "%Y-%m-%d %H:%M:%S", &local_time);
    }
    milliseconds = event->realtime_nsec / 1000000;

    fp = fopen(LOG_FILE_PATH, "a");
    if (!fp) {
        perror("Open event log");
        return;
    }

    fprintf(fp, "[%s.%03d] %s - %s",
            timestamp, milliseconds,
            event_source_name(event->source),
            event_code_name(event->code));

    if (event->detail[0] != '\0')
        fprintf(fp, " | %s", event->detail);

    fputc('\n', fp);
    fflush(fp);
    fclose(fp);

    printf("[P4 LOGGER] %s - %s\n",
           event_source_name(event->source),
           event_code_name(event->code));
}
