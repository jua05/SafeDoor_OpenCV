#define _POSIX_C_SOURCE 200809L
#include "processes.h"
#include "ipc.h"
#include "logger.h"
#include "telegram.h"
#include "alert_workers.h"
#include "config.h"
#include "console.h"

#include <stdio.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <json-c/json.h>

static volatile sig_atomic_t logger_running = 1;

static void stop_logger(int signo)
{
    (void)signo;
    logger_running = 0;
}

static void short_pause(void)
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR && logger_running) {
    }
}

/* UDP 127.0.0.1:VISION_ALERT_UDP_PORT, non-blocking: camera (Python) alerts */
static int open_vision_alert_socket(void)
{
    struct sockaddr_in addr;
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(VISION_ALERT_UDP_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[P4 LOGGER] UDP %d in use; camera alerts disabled\n", VISION_ALERT_UDP_PORT);
        close(sock);
        return -1;
    }
    return sock;
}

static const char *json_text(json_object *root, const char *key)
{
    json_object *value = NULL;
    if (root && json_object_object_get_ex(root, key, &value) &&
        json_object_is_type(value, json_type_string))
        return json_object_get_string(value);
    return "";
}

/* Reads every pending camera alert: log first, then hand off to threads A/B. */
static int drain_vision_alerts(int sock, AlertWorkers *workers)
{
    char buffer[4096];
    int handled = 0;
    for (;;) {
        ssize_t n = recv(sock, buffer, sizeof(buffer) - 1, 0);
        if (n <= 0)
            break;
        buffer[n] = '\0';
        json_object *root = json_tokener_parse(buffer);
        if (!root) {
            fprintf(stderr, "[P4 LOGGER] Bad camera alert JSON\n");
            continue;
        }
        const char *kind = json_text(root, "kind");
        const char *text = json_text(root, "text");
        const char *photo = json_text(root, "photo");
        logger_write_vision(kind, text, photo);
        VLOG("[P4 LOGGER] VISION %s: %s\n", kind, text);
        alert_workers_submit(workers, kind, text, photo, json_text(root, "speech"));
        json_object_put(root);
        handled++;
    }
    return handled;
}

void run_logger_process(int queue_id)
{
    TelegramClient *telegram = NULL;
    AlertWorkers *workers = NULL;
    int alert_sock;

    signal(SIGINT, stop_logger);
    signal(SIGTERM, stop_logger);

    VLOG("[P4 LOGGER] Writing events to %s\n", LOG_FILE_PATH);

    if (telegram_client_init(&telegram) == 0 && telegram) {
        if (telegram_client_start_receiver(telegram) < 0)
            fprintf(stderr, "[P4 LOGGER] Telegram receiver did not start; outgoing alerts remain available.\n");
    } else {
        fprintf(stderr, "[P4 LOGGER] Telegram initialization failed; local TXT logging remains enabled.\n");
    }
    if (alert_workers_start(&workers, telegram) < 0)
        fprintf(stderr, "[P4 LOGGER] Alert worker threads failed to start\n");
    alert_sock = open_vision_alert_socket();
    fflush(stdout);

    while (logger_running) {
        int vision_handled = (alert_sock >= 0) ? drain_vision_alerts(alert_sock, workers) : 0;
        EventMessage event;
        int rc = ipc_receive_event(queue_id,
                                   DECISION_TO_LOGGER_MTYPE,
                                   &event);
        if (rc == 1) {
            /* Always save locally first, even if the network is unavailable. */
            logger_write_event(&event);
            /* 센서 5초 요약 전송은 끔: 방문 단위 알림은 카메라(Python)가 모아서 보냄 */
            if (telegram && TELEGRAM_SENSOR_SUMMARY)
                (void)telegram_client_notify_event(telegram, &event);
        } else if (rc < 0) {
            if (logger_running)
                fprintf(stderr, "[P4 LOGGER] Message queue stopped or failed\n");
            break;
        } else if (!vision_handled) {
            short_pause();
        }
    }

    /* Workers use the Telegram client, so stop them first. */
    alert_workers_stop(workers);
    if (alert_sock >= 0)
        close(alert_sock);
    if (telegram)
        telegram_client_shutdown(telegram);

    VLOG("[P4 LOGGER] Stopped\n");
    fflush(stdout);
}
