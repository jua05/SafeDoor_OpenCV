#define _POSIX_C_SOURCE 200809L
#include "processes.h"
#include "sensor.h"
#include "button.h"
#include "ipc.h"
#include "config.h"
#include "console.h"

#include <stdio.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

static volatile sig_atomic_t sensor_running = 1;

static void stop_sensor(int signo)
{
    (void)signo;
    sensor_running = 0;
}

static uint64_t now_monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t deadline_ns)
{
    struct timespec deadline;
    deadline.tv_sec = (time_t)(deadline_ns / 1000000000ULL);
    deadline.tv_nsec = (long)(deadline_ns % 1000000000ULL);
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
                             &deadline, NULL);
    } while (rc == EINTR && sensor_running);
}

/* 감시 모드 control from the camera (safedoor_camera.py), UDP 127.0.0.1:SENSOR_CONTROL_UDP_PORT:
 *   {"type":"visit","value":1}  heartbeat every second while the camera is judging a visit
 *   {"type":"visit","value":0}  camera saw no person for 10 s -> end 감시 모드 */
static int open_control_socket(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (sock < 0) {
        perror("[P2 SENSOR] control socket");
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SENSOR_CONTROL_UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[P2 SENSOR] control socket bind");
        close(sock);
        return -1;
    }
    return sock;
}

/* Returns 1 = heartbeat, 0 = end visit, -1 = nothing. */
static int read_control(int sock)
{
    int result = -1;
    char buf[128];
    for (;;) {
        ssize_t n = recv(sock, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;
        buf[n] = '\0';
        if (!strstr(buf, "\"visit\""))
            continue;
        if (strstr(buf, "\"value\":0") || strstr(buf, "\"value\": 0"))
            result = 0;
        else if (result != 0)
            result = 1;
    }
    return result;
}

static void send_sensor_event(const EventMessage *event, void *user_data)
{
    int queue_id = *(int *)user_data;
    if (ipc_send_event(queue_id, SENSOR_TO_DECISION_MTYPE, event) < 0)
        fprintf(stderr, "[SENSOR] Failed to send event to decision process\n");
}

void run_sensor_process(int queue_id)
{
    SensorSystem *sensors = NULL;
    ButtonInput *button = NULL;

    signal(SIGINT, stop_sensor);
    signal(SIGTERM, stop_sensor);

    VLOG("[P2 SENSOR] Starting sensor process (ADXL345 x2 + HC-SR04 + button)\n");
    fflush(stdout);

    if (sensor_system_init(&sensors) < 0) {
        fprintf(stderr, "[P2 SENSOR] Sensor initialization failed\n");
        _exit(2);
    }

    if (button_input_init(&button) < 0) {
        fprintf(stderr, "[P2 SENSOR] Button initialization failed\n");
        sensor_system_close(sensors);
        _exit(3);
    }

    int control = open_control_socket();
    int was_active = 0;
    uint64_t last_heartbeat_ns = 0;

    uint64_t next_tick = now_monotonic_ns();
    while (sensor_running) {
        uint64_t now = now_monotonic_ns();
        if (now == 0)
            break;

        if (sensor_system_poll(sensors, send_sensor_event, &queue_id) < 0) {
            fprintf(stderr, "[P2 SENSOR] Sensor read error; stopping process\n");
            break;
        }

        int active = sensor_system_presence_active(sensors);
        if (active && !was_active)
            last_heartbeat_ns = now_monotonic_ns();   /* camera gets 20 s to start */
        was_active = active;

        int msg = control >= 0 ? read_control(control) : -1;
        if (msg == 1)
            last_heartbeat_ns = now_monotonic_ns();
        if (active && msg == 0) {
            sensor_system_end_presence(sensors, "카메라에 사람이 10초 동안 안 보임", send_sensor_event, &queue_id);
            active = was_active = 0;
        } else if (active && now_monotonic_ns() - last_heartbeat_ns >= VISIT_HEARTBEAT_TIMEOUT_NS) {
            sensor_system_end_presence(sensors, "카메라 응답 없음 (20초) -> 안전하게 종료", send_sensor_event, &queue_id);
            active = was_active = 0;
        }

        /* Button is read always (debounce state stays correct) but used only in 감시 모드. */
        int button_result = button_input_poll_press(button, now_monotonic_ns());
        if (button_result < 0) {
            fprintf(stderr, "[P2 SENSOR] Button read error\n");
            break;
        }
        if (button_result == 1 && active) {
            EventMessage event;
            event_message_init(&event, EVENT_BUTTON_PRESS, SOURCE_BUTTON,
                               1.0, 0.0, 0.0, "Button pressed (debounced)");
            ipc_send_event(queue_id, SENSOR_TO_DECISION_MTYPE, &event);
            printf("[버튼] 눌림 (키패드)\n");
        }

        next_tick += SENSOR_LOOP_PERIOD_NS;
        now = now_monotonic_ns();
        if (next_tick <= now)
            next_tick = now + SENSOR_LOOP_PERIOD_NS;
        sleep_until(next_tick);
    }

    VLOG("[P2 SENSOR] Releasing sensor resources\n");
    if (control >= 0)
        close(control);
    button_input_close(button);
    sensor_system_close(sensors);
    fflush(stdout);
}
