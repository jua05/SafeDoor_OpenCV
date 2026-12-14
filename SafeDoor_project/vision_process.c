/*
 * SafeDoor P1 - Vision process.
 *
 * Runs safedoor_camera.py (same folder; YOLO + face recognition) as a child process and
 * relays P3 decision events to it over UDP 127.0.0.1:5005 (JSON one line):
 *   EVENT_PRESENCE_ON/OFF        -> {"type":"presence","value":1|0}  (camera on/off)
 *   EVENT_HANDLE_ROTATION        -> {"type":"handle"}
 *   EVENT_KNOCK / STRONG_KNOCK   -> {"type":"knock"}
 *   EVENT_BUTTON_PRESS           -> {"type":"keypad"}
 * The presence state is also re-sent every second so the Python side recovers
 * after it (re)starts and misses the edge.
 */
#define _POSIX_C_SOURCE 200809L
#include "processes.h"
#include "ipc.h"
#include "config.h"
#include "console.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t vision_running = 1;

static void stop_vision(int signo)
{
    (void)signo;
    vision_running = 0;
}

static void short_pause(void)
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR && vision_running) {
    }
}

static const char *setting(const char *env_key, const char *fallback)
{
    const char *v = getenv(env_key);
    return (v && v[0]) ? v : fallback;
}

static pid_t start_python(void)
{
    const char *python = setting("SAFEDOOR_PYTHON", VISION_PYTHON);
    const char *script = setting("SAFEDOOR_VISION_SCRIPT", VISION_SCRIPT);
    const char *headless = getenv("DISPLAY") ? NULL : "--headless";

    if (access(python, X_OK) != 0 || access(script, R_OK) != 0) {
        fprintf(stderr, "[P1 VISION] Cannot find %s or %s (run ./safedoor from SafeDoor_project)\n",
                python, script);
        return -1;
    }

    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        perror("[P1 VISION] fork");
        return -1;
    }
    if (pid == 0) {
        /* libcamera prints many INFO lines when the camera opens; show only errors
         * (SAFEDOOR_VERBOSE=1 keeps them). */
        if (!console_verbose())
            setenv("LIBCAMERA_LOG_LEVELS", "*:ERROR", 0);
        if (!console_verbose())
            setenv("OPENCV_LOG_LEVEL", "ERROR", 0);   /* SFace "Targets are not supported" warnings */
        /* OpenCV's Qt has only the xcb plugin; asking for it avoids the "wayland" warning. */
        setenv("QT_QPA_PLATFORM", "xcb", 0);
        /* -u: unbuffered so Python logs appear in this terminal immediately */
        execl(python, python, "-u", script, headless, (char *)NULL);
        perror("[P1 VISION] exec python");
        _exit(127);
    }
    VLOG("[P1 VISION] Started %s (PID %ld)%s\n", script, (long)pid,
           headless ? " headless (no DISPLAY)" : "");
    fflush(stdout);
    return pid;
}

static void stop_python(pid_t pid)
{
    if (pid <= 0)
        return;
    kill(pid, SIGINT); /* Python cleans up camera on KeyboardInterrupt */
    for (int i = 0; i < 50; i++) {
        pid_t r = waitpid(pid, NULL, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD))
            return;
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "[P1 VISION] Python did not stop in 5 s; killing\n");
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static void send_json(int sock, const struct sockaddr_in *dst, const char *json)
{
    if (sendto(sock, json, strlen(json), 0,
               (const struct sockaddr *)dst, sizeof(*dst)) < 0 && errno != ECONNREFUSED)
        perror("[P1 VISION] sendto");
}

static uint64_t monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

void run_vision_process(int queue_id)
{
    struct sockaddr_in dst;
    int sock;
    pid_t child;
    int presence = 0;
    uint64_t last_presence_send = 0;
    uint64_t restart_at = 0;

    signal(SIGINT, stop_vision);
    signal(SIGTERM, stop_vision);

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("[P1 VISION] socket");
        return;
    }
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(VISION_UDP_PORT);
    inet_pton(AF_INET, VISION_UDP_HOST, &dst.sin_addr);

    child = start_python();
    if (child < 0)
        restart_at = monotonic_sec() + VISION_RESTART_DELAY_SEC;

    while (vision_running) {
        EventMessage event;
        int rc = ipc_receive_event(queue_id, DECISION_TO_VISION_MTYPE, &event);
        const char *json = NULL;

        if (rc < 0)
            break;
        if (rc == 1) {
            switch (event.code) {
            case EVENT_PRESENCE_ON:     presence = 1; last_presence_send = 0; break;
            case EVENT_PRESENCE_OFF:    presence = 0; last_presence_send = 0; break;
            case EVENT_HANDLE_ROTATION: json = "{\"type\":\"handle\"}"; break;
            case EVENT_KNOCK:
            case EVENT_STRONG_KNOCK:    json = "{\"type\":\"knock\"}"; break;
            case EVENT_BUTTON_PRESS:    json = "{\"type\":\"keypad\"}"; break;
            default: break;
            }
            if (json)
                send_json(sock, &dst, json);
        }

        uint64_t now = monotonic_sec();
        if (last_presence_send == 0 || now - last_presence_send >= 1) {
            send_json(sock, &dst, presence ? "{\"type\":\"presence\",\"value\":1}"
                                           : "{\"type\":\"presence\",\"value\":0}");
            last_presence_send = now;
        }

        /* Restart Python if it exits unexpectedly */
        if (child > 0) {
            int status;
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == child) {
                fprintf(stderr, "[P1 VISION] Python exited (%s %d); restarting in %d s\n",
                        WIFEXITED(status) ? "code" : "signal",
                        WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status),
                        VISION_RESTART_DELAY_SEC);
                child = -1;
                restart_at = now + VISION_RESTART_DELAY_SEC;
            }
        } else if (vision_running && now >= restart_at) {
            child = start_python();
            if (child < 0)
                restart_at = now + VISION_RESTART_DELAY_SEC;
        }

        if (rc == 0)
            short_pause();
    }

    stop_python(child);
    close(sock);
    VLOG("[P1 VISION] Stopped\n");
    fflush(stdout);
}
