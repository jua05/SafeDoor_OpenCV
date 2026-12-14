#define _POSIX_C_SOURCE 200809L
#include "sensor.h"
#include "config.h"
#include "console.h"
#include "ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <gpiod.h>

#define REG_DEVID        0x00
#define REG_BW_RATE      0x2C
#define REG_POWER_CTL    0x2D
#define REG_DATA_FORMAT  0x31
#define REG_DATAX0       0x32

#define BASELINE_SAMPLES 100
#define BASELINE_PERIOD_NS 10000000ULL
#define ECHO_BUFFER_SIZE 16
/* ADXL345 safety: a missing or flaky board must not stop the ultrasonic sensor or button. */
#define ADXL_FAIL_LIMIT  5               /* consecutive read errors before the board is marked offline */
#define ADXL_RETRY_NS    2000000000ULL   /* try to reconnect an offline board every 2 s */

struct SensorSystem {
    int i2c_fd;
    struct gpiod_chip *gpio_chip;
    struct gpiod_line_request *gpio_request;
    struct gpiod_edge_event_buffer *edge_buffer;
    int echo_fd;

    uint64_t next_ultrasonic_trigger_ns;
    uint64_t echo_timeout_ns;
    uint64_t echo_rise_ns;
    bool echo_waiting;

    uint64_t presence_candidate_since_ns;
    uint64_t last_valid_echo_ns;
    uint64_t last_near_ns;        /* last reading within 1 m (grace for missed readings) */
    bool presence_active;
    double last_distance_cm;

    bool handle_ok;               /* false: board offline, rotation detection paused */
    bool door_ok;                 /* false: board offline, knock detection paused */
    unsigned handle_fails;
    unsigned door_fails;
    uint64_t handle_retry_ns;
    uint64_t door_retry_ns;

    double handle_gravity[3];
    double handle_reference[3];
    bool handle_filter_ready;
    bool rotation_latched;
    uint64_t last_rotation_ns;

    double knock_gravity[3];
    bool knock_filter_ready;
    bool knock_active;
    uint64_t knock_start_ns;
    uint64_t knock_quiet_since_ns;
    uint64_t last_knock_start_ns;
    uint64_t last_knock_end_ns;
    double knock_peak_g;
};

static uint64_t monotonic_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_for_ns(uint64_t ns)
{
    struct timespec req;
    req.tv_sec = (time_t)(ns / 1000000000ULL);
    req.tv_nsec = (long)(ns % 1000000000ULL);
    while (nanosleep(&req, &req) < 0 && errno == EINTR) {
        /* Retry remaining time. */
    }
}

static void emit_event(SensorEventCallback callback, void *user_data,
                       int code, int source,
                       double value1, double value2, double value3,
                       const char *detail)
{
    EventMessage event;
    if (!callback)
        return;
    event_message_init(&event, code, source,
                       value1, value2, value3, detail);
    callback(&event, user_data);
}

static int i2c_select(int fd, uint8_t address)
{
    if (ioctl(fd, I2C_SLAVE, address) < 0)
        return -1;
    return 0;
}

static int i2c_read_register(int fd, uint8_t address,
                             uint8_t reg, uint8_t *value)
{
    if (i2c_select(fd, address) < 0)
        return -1;
    if (write(fd, &reg, 1) != 1)
        return -1;
    if (read(fd, value, 1) != 1)
        return -1;
    return 0;
}

static int i2c_write_register(int fd, uint8_t address,
                              uint8_t reg, uint8_t value)
{
    uint8_t data[2] = {reg, value};
    if (i2c_select(fd, address) < 0)
        return -1;
    if (write(fd, data, sizeof(data)) != (ssize_t)sizeof(data))
        return -1;
    return 0;
}

static int adxl_init(int fd, uint8_t address, const char *name)
{
    uint8_t id = 0;
    if (i2c_read_register(fd, address, REG_DEVID, &id) < 0)
        return -1;
    if (id != 0xE5) {
        fprintf(stderr, "%s: unexpected DEVID 0x%02X (expected 0xE5)\n",
                name, id);
        return -1;
    }
    if (i2c_write_register(fd, address, REG_POWER_CTL, 0x00) < 0)
        return -1;
    if (i2c_write_register(fd, address, REG_BW_RATE, ADXL_ODR_REGISTER) < 0)
        return -1;
    /* FULL_RES=1, range bits 00 (+/-2g). */
    if (i2c_write_register(fd, address, REG_DATA_FORMAT, 0x08) < 0)
        return -1;
    if (i2c_write_register(fd, address, REG_POWER_CTL, 0x08) < 0)
        return -1;
    VLOG("[SENSOR] %s ADXL345 ready at 0x%02X (100 Hz)\n", name, address);
    return 0;
}

static int adxl_read(int fd, uint8_t address,
                     double accel_g[3])
{
    uint8_t reg = REG_DATAX0;
    uint8_t data[6];
    int16_t raw[3];

    if (i2c_select(fd, address) < 0)
        return -1;
    if (write(fd, &reg, 1) != 1)
        return -1;
    if (read(fd, data, sizeof(data)) != (ssize_t)sizeof(data))
        return -1;

    raw[0] = (int16_t)((uint16_t)data[0] | ((uint16_t)data[1] << 8));
    raw[1] = (int16_t)((uint16_t)data[2] | ((uint16_t)data[3] << 8));
    raw[2] = (int16_t)((uint16_t)data[4] | ((uint16_t)data[5] << 8));

    accel_g[0] = raw[0] * ADXL_SCALE_G_PER_LSB;
    accel_g[1] = raw[1] * ADXL_SCALE_G_PER_LSB;
    accel_g[2] = raw[2] * ADXL_SCALE_G_PER_LSB;
    return 0;
}

static int gpio_init(SensorSystem *s)
{
    struct gpiod_line_settings *trig_settings = NULL;
    struct gpiod_line_settings *echo_settings = NULL;
    struct gpiod_line_config *line_config = NULL;
    const unsigned int trig_offset = GPIO_HCSR04_TRIG;
    const unsigned int echo_offset = GPIO_HCSR04_ECHO;
    int result = -1;

    s->gpio_chip = gpiod_chip_open(GPIO_CHIP_PATH);
    if (!s->gpio_chip) {
        perror("gpiod_chip_open for HC-SR04");
        goto out;
    }

    trig_settings = gpiod_line_settings_new();
    echo_settings = gpiod_line_settings_new();
    line_config = gpiod_line_config_new();
    if (!trig_settings || !echo_settings || !line_config) {
        perror("gpiod line settings/config allocation");
        goto out;
    }

    if (gpiod_line_settings_set_direction(
            trig_settings, GPIOD_LINE_DIRECTION_OUTPUT) < 0 ||
        gpiod_line_settings_set_output_value(
            trig_settings, GPIOD_LINE_VALUE_INACTIVE) < 0) {
        perror("Configure HC-SR04 TRIG");
        goto out;
    }

    if (gpiod_line_settings_set_direction(
            echo_settings, GPIOD_LINE_DIRECTION_INPUT) < 0 ||
        gpiod_line_settings_set_bias(
            echo_settings, GPIOD_LINE_BIAS_DISABLED) < 0 ||
        gpiod_line_settings_set_edge_detection(
            echo_settings, GPIOD_LINE_EDGE_BOTH) < 0 ||
        gpiod_line_settings_set_event_clock(
            echo_settings, GPIOD_LINE_CLOCK_MONOTONIC) < 0) {
        perror("Configure HC-SR04 ECHO");
        goto out;
    }

    if (gpiod_line_config_add_line_settings(
            line_config, &trig_offset, 1, trig_settings) < 0 ||
        gpiod_line_config_add_line_settings(
            line_config, &echo_offset, 1, echo_settings) < 0) {
        perror("Add HC-SR04 GPIO line settings");
        goto out;
    }

    s->gpio_request = gpiod_chip_request_lines(s->gpio_chip, NULL, line_config);
    if (!s->gpio_request) {
        perror("Request HC-SR04 GPIO lines");
        goto out;
    }

    s->edge_buffer = gpiod_edge_event_buffer_new(ECHO_BUFFER_SIZE);
    if (!s->edge_buffer) {
        perror("Allocate ECHO edge event buffer");
        goto out;
    }

    s->echo_fd = gpiod_line_request_get_fd(s->gpio_request);
    result = 0;

out:
    if (trig_settings)
        gpiod_line_settings_free(trig_settings);
    if (echo_settings)
        gpiod_line_settings_free(echo_settings);
    if (line_config)
        gpiod_line_config_free(line_config);
    return result;
}

static void gpio_close(SensorSystem *s)
{
    if (s->edge_buffer) {
        gpiod_edge_event_buffer_free(s->edge_buffer);
        s->edge_buffer = NULL;
    }
    if (s->gpio_request) {
        gpiod_line_request_release(s->gpio_request);
        s->gpio_request = NULL;
    }
    if (s->gpio_chip) {
        gpiod_chip_close(s->gpio_chip);
        s->gpio_chip = NULL;
    }
}

static double vector_norm(const double v[3])
{
    return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

static double angle_between_vectors_deg(const double a[3], const double b[3])
{
    double na = vector_norm(a);
    double nb = vector_norm(b);
    double dot;
    double cosine;

    if (na < 1e-6 || nb < 1e-6)
        return 0.0;

    dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    cosine = dot / (na * nb);
    if (cosine > 1.0) cosine = 1.0;
    if (cosine < -1.0) cosine = -1.0;
    return acos(cosine) * (180.0 / 3.14159265358979323846);
}

static void presence_set(SensorSystem *s, bool active,
                         double distance_cm,
                         SensorEventCallback callback, void *user_data)
{
    char detail[128];
    if (s->presence_active == active)
        return;

    s->presence_active = active;
    if (active) {
        /* 감시 모드 시작: handle-angle reference, ultrasonic stops (no new triggers). */
        memcpy(s->handle_reference, s->handle_gravity,
               sizeof(s->handle_reference));
        s->rotation_latched = false;
        s->knock_active = false;
        s->knock_quiet_since_ns = 0;
        snprintf(detail, sizeof(detail),
                 "Person remained within %.1f cm for at least %.0f seconds; ultrasonic off, motion/button/camera on",
                 distance_cm, ULTRASONIC_DWELL_NS / 1e9);
        printf("\n[감시 시작] %.1f cm에서 %.0f초 유지 -> 초음파 끔 / 문고리·두드림·버튼·카메라 켬\n",
               distance_cm, ULTRASONIC_DWELL_NS / 1e9);
        fflush(stdout);
        emit_event(callback, user_data, EVENT_PRESENCE_ON,
                   SOURCE_ULTRASONIC, distance_cm, ULTRASONIC_DWELL_NS / 1e9, 0.0, detail);
    } else {
        s->presence_candidate_since_ns = 0;
        s->rotation_latched = false;
        s->knock_active = false;
        s->knock_quiet_since_ns = 0;
        s->last_near_ns = 0;
        s->last_valid_echo_ns = 0;
        s->echo_waiting = false;
        s->echo_rise_ns = 0;
        s->next_ultrasonic_trigger_ns = monotonic_now_ns();   /* ultrasonic back on */
        snprintf(detail, sizeof(detail),
                 "Visit ended; motion/button/camera off, ultrasonic on");
        (void)distance_cm;
        printf("[대기] 문고리·두드림·버튼·카메라 끔 / 초음파 다시 켬\n\n");
        fflush(stdout);
        emit_event(callback, user_data, EVENT_PRESENCE_OFF,
                   SOURCE_ULTRASONIC, distance_cm, 0.0, 0.0, detail);
    }
}

/* Console only: shows the ultrasonic state while waiting for the 3-second dwell. */
static int ultrasonic_progress_sec = -1;

static void ultrasonic_candidate_reset(SensorSystem *s, double distance_cm, uint64_t now_ns)
{
    (void)distance_cm;
    (void)now_ns;
    if (s->presence_candidate_since_ns != 0 && !s->presence_active) {
        printf("[초음파] 감지 해제\n");
        fflush(stdout);
    }
    s->presence_candidate_since_ns = 0;
    ultrasonic_progress_sec = -1;
}

/* SAFEDOOR_SONAR_DEBUG=1 ./safedoor -> prints every HC-SR04 reading (for testing the sensor) */
static int sonar_debug(void)
{
    static int value = -1;
    if (value < 0) {
        const char *v = getenv("SAFEDOOR_SONAR_DEBUG");
        value = (v && *v && *v != '0') ? 1 : 0;
    }
    return value;
}

static void handle_distance(SensorSystem *s, double distance_cm,
                            uint64_t event_time_ns,
                            SensorEventCallback callback, void *user_data)
{
    if (sonar_debug()) {
        printf("[초음파 측정] %6.1f cm %s\n", distance_cm,
               distance_cm <= ULTRASONIC_NEAR_CM ? "<= 가까움" :
               distance_cm > ULTRASONIC_CLEAR_CM ? "   멀음" : "   (경계)");
        fflush(stdout);
    }
    s->last_valid_echo_ns = event_time_ns;
    s->last_distance_cm = distance_cm;
    if (s->presence_active)
        return;   /* 감시 모드: ultrasonic is off (late echo) */

    if (distance_cm >= ULTRASONIC_MIN_CM &&
        distance_cm <= ULTRASONIC_NEAR_CM) {
        s->last_near_ns = event_time_ns;
        if (s->presence_candidate_since_ns == 0) {
            s->presence_candidate_since_ns = event_time_ns;
            if (!s->presence_active) {
                printf("[초음파] 감지 (%.1f cm) - %.0f초 유지되면 접근 확정\n",
                       distance_cm, ULTRASONIC_DWELL_NS / 1e9);
                fflush(stdout);
                ultrasonic_progress_sec = 0;
            }
        }

        if (!s->presence_active && event_time_ns >= s->presence_candidate_since_ns) {
            int held = (int)((event_time_ns - s->presence_candidate_since_ns) / 1000000000ULL);
            if (held > ultrasonic_progress_sec && event_time_ns - s->presence_candidate_since_ns < ULTRASONIC_DWELL_NS) {
                printf("[초음파] 감지 유지 %d/%.0f초 (%.1f cm)\n", held, ULTRASONIC_DWELL_NS / 1e9, distance_cm);
                fflush(stdout);
                ultrasonic_progress_sec = held;
            }
        }

        if (!s->presence_active &&
            event_time_ns >= s->presence_candidate_since_ns &&
            event_time_ns - s->presence_candidate_since_ns >= ULTRASONIC_DWELL_NS) {
            presence_set(s, true, distance_cm, callback, user_data);
        }
    }
    /* Farther than 1 m: the count is reset only after ULTRASONIC_GRACE_NS without a
     * near reading (checked in sensor_system_poll), so one missed reading does not restart it. */
}

static void process_echo_events(SensorSystem *s,
                                SensorEventCallback callback, void *user_data)
{
    struct pollfd pfd;
    int poll_result;

    pfd.fd = s->echo_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    poll_result = poll(&pfd, 1, 0);
    if (poll_result <= 0 || !(pfd.revents & POLLIN))
        return;

    int count = gpiod_line_request_read_edge_events(
        s->gpio_request, s->edge_buffer, ECHO_BUFFER_SIZE);
    if (count < 0) {
        perror("Read HC-SR04 edge events");
        return;
    }

    for (int i = 0; i < count; i++) {
        struct gpiod_edge_event *event =
            gpiod_edge_event_buffer_get_event(s->edge_buffer, (unsigned long)i);
        if (!event)
            continue;
        if (gpiod_edge_event_get_line_offset(event) != GPIO_HCSR04_ECHO)
            continue;

        uint64_t timestamp = gpiod_edge_event_get_timestamp_ns(event);
        enum gpiod_edge_event_type type =
            gpiod_edge_event_get_event_type(event);

        if (type == GPIOD_EDGE_EVENT_RISING_EDGE) {
            if (s->echo_waiting)
                s->echo_rise_ns = timestamp;
        } else if (type == GPIOD_EDGE_EVENT_FALLING_EDGE) {
            if (s->echo_waiting && s->echo_rise_ns != 0 &&
                timestamp > s->echo_rise_ns) {
                uint64_t pulse_ns = timestamp - s->echo_rise_ns;
                double pulse_us = (double)pulse_ns / 1000.0;
                double distance_cm = pulse_us / 58.0;

                s->echo_waiting = false;
                s->echo_rise_ns = 0;

                if (distance_cm >= ULTRASONIC_MIN_CM &&
                    distance_cm <= ULTRASONIC_MAX_CM) {
                    handle_distance(s, distance_cm, timestamp,
                                    callback, user_data);
                } else if (sonar_debug()) {
                    printf("[초음파 측정] %6.1f cm 범위 밖 -> 버림\n", distance_cm);
                    fflush(stdout);
                }
            }
        }
    }
}

static void trigger_ultrasonic(SensorSystem *s, uint64_t now_ns)
{
    if (now_ns < s->next_ultrasonic_trigger_ns)
        return;

    /* If the previous echo did not finish, do not overlap measurements. */
    if (s->echo_waiting && now_ns < s->echo_timeout_ns) {
        s->next_ultrasonic_trigger_ns = now_ns + 5000000ULL;
        return;
    }

    s->echo_waiting = false;
    s->echo_rise_ns = 0;

    if (gpiod_line_request_set_value(
            s->gpio_request, GPIO_HCSR04_TRIG,
            GPIOD_LINE_VALUE_INACTIVE) < 0) {
        perror("Set HC-SR04 TRIG LOW");
        return;
    }
    sleep_for_ns(2000ULL);

    if (gpiod_line_request_set_value(
            s->gpio_request, GPIO_HCSR04_TRIG,
            GPIOD_LINE_VALUE_ACTIVE) < 0) {
        perror("Set HC-SR04 TRIG HIGH");
        return;
    }
    sleep_for_ns(15000ULL);

    if (gpiod_line_request_set_value(
            s->gpio_request, GPIO_HCSR04_TRIG,
            GPIOD_LINE_VALUE_INACTIVE) < 0) {
        perror("Set HC-SR04 TRIG LOW after pulse");
        return;
    }

    s->echo_waiting = true;
    s->echo_timeout_ns = now_ns + ULTRASONIC_ECHO_TIMEOUT_NS;
    s->next_ultrasonic_trigger_ns = now_ns + ULTRASONIC_TRIGGER_INTERVAL_NS;
}

static void update_rotation_detector(SensorSystem *s,
                                     const double accel[3],
                                     SensorEventCallback callback,
                                     void *user_data,
                                     uint64_t now_ns)
{
    if (!s->handle_filter_ready) {
        memcpy(s->handle_gravity, accel, sizeof(s->handle_gravity));
        s->handle_filter_ready = true;
        return;
    }

    double g = vector_norm(accel);
    if (g < ROTATION_VALID_MIN_G || g > ROTATION_VALID_MAX_G)
        return;   /* bad read or shock: does not move the handle angle */

    for (int axis = 0; axis < 3; axis++) {
        s->handle_gravity[axis] += ROTATION_FILTER_ALPHA *
            (accel[axis] - s->handle_gravity[axis]);
    }

    if (!s->presence_active)
        return;

    double angle = angle_between_vectors_deg(
        s->handle_reference, s->handle_gravity);

    if (!s->rotation_latched && angle >= ROTATION_THRESHOLD_DEG &&
        (s->last_rotation_ns == 0 ||
         now_ns - s->last_rotation_ns >= ROTATION_COOLDOWN_NS)) {
        char detail[128];
        snprintf(detail, sizeof(detail),
                 "Handle tilt changed by %.1f degrees (initial threshold %.1f degrees)",
                 angle, ROTATION_THRESHOLD_DEG);
        emit_event(callback, user_data, EVENT_HANDLE_ROTATION,
                   SOURCE_HANDLE_ADXL345, angle,
                   ROTATION_THRESHOLD_DEG, 0.0, detail);
        printf("[문고리] 회전 감지 (%.1f도, 기준 %.0f도)\n", angle, ROTATION_THRESHOLD_DEG);
        s->rotation_latched = true;
        s->last_rotation_ns = now_ns;
    }

    if (s->rotation_latched && angle <= ROTATION_REARM_DEG)
        s->rotation_latched = false;
}

static void finish_knock(SensorSystem *s,
                         SensorEventCallback callback,
                         void *user_data,
                         uint64_t end_ns)
{
    if (!s->knock_active)
        return;

    double duration_ms = (double)(end_ns - s->knock_start_ns) / 1000000.0;
    double gap_ms = 0.0;
    if (s->last_knock_start_ns != 0 &&
        s->knock_start_ns > s->last_knock_start_ns) {
        gap_ms = (double)(s->knock_start_ns - s->last_knock_start_ns) / 1000000.0;
    }

    int code = (s->knock_peak_g >= KNOCK_STRONG_THRESHOLD_G)
             ? EVENT_STRONG_KNOCK : EVENT_KNOCK;
    char detail[128];
    snprintf(detail, sizeof(detail),
             "%s impact peak=%.3f g, duration=%.1f ms, start-to-start gap=%.1f ms",
             code == EVENT_STRONG_KNOCK ? "Strong" : "Knock",
             s->knock_peak_g, duration_ms, gap_ms);

    emit_event(callback, user_data, code, SOURCE_DOOR_ADXL345,
               s->knock_peak_g, duration_ms, gap_ms, detail);
    printf("[두드림] 감지%s (세기 %.2f g)\n", code == EVENT_STRONG_KNOCK ? " - 강하게" : "", s->knock_peak_g);
    VLOG("         duration %.1f ms, gap %.1f ms\n", duration_ms, gap_ms);

    s->last_knock_start_ns = s->knock_start_ns;
    s->last_knock_end_ns = end_ns;
    s->knock_active = false;
    s->knock_quiet_since_ns = 0;
}

static void update_knock_detector(SensorSystem *s,
                                  const double accel[3],
                                  SensorEventCallback callback,
                                  void *user_data,
                                  uint64_t now_ns)
{
    double highpass[3];
    double dynamic_g;

    if (!s->knock_filter_ready) {
        memcpy(s->knock_gravity, accel, sizeof(s->knock_gravity));
        s->knock_filter_ready = true;
        return;
    }

    for (int axis = 0; axis < 3; axis++) {
        s->knock_gravity[axis] += KNOCK_FILTER_ALPHA *
            (accel[axis] - s->knock_gravity[axis]);
        highpass[axis] = accel[axis] - s->knock_gravity[axis];
    }

    dynamic_g = vector_norm(highpass);

    if (!s->presence_active) {
        s->knock_active = false;
        s->knock_quiet_since_ns = 0;
        return;
    }

    if (!s->knock_active) {
        bool cooldown_finished =
            s->last_knock_end_ns == 0 ||
            now_ns - s->last_knock_end_ns >= KNOCK_REFRACTORY_NS;

        if (cooldown_finished && dynamic_g >= KNOCK_THRESHOLD_G) {
            s->knock_active = true;
            s->knock_start_ns = now_ns;
            s->knock_peak_g = dynamic_g;
            s->knock_quiet_since_ns = 0;
        }
        return;
    }

    if (dynamic_g > s->knock_peak_g)
        s->knock_peak_g = dynamic_g;

    if (dynamic_g <= KNOCK_RELEASE_THRESHOLD_G) {
        if (s->knock_quiet_since_ns == 0)
            s->knock_quiet_since_ns = now_ns;

        if (now_ns - s->knock_quiet_since_ns >= KNOCK_QUIET_TIME_NS) {
            finish_knock(s, callback, user_data, now_ns);
            return;
        }
    } else {
        s->knock_quiet_since_ns = 0;
    }

    if (now_ns - s->knock_start_ns >= KNOCK_MAX_EVENT_NS)
        finish_knock(s, callback, user_data, now_ns);
}

int sensor_system_init(SensorSystem **out_system)
{
    SensorSystem *s;
    int count = 0;
    double handle_sum[3] = {0.0, 0.0, 0.0};
    double knock_sum[3] = {0.0, 0.0, 0.0};

    if (!out_system)
        return -1;
    *out_system = NULL;

    s = calloc(1, sizeof(*s));
    if (!s)
        return -1;
    s->i2c_fd = -1;
    s->echo_fd = -1;

    s->i2c_fd = open(I2C_DEVICE_PATH, O_RDWR);
    if (s->i2c_fd < 0) {
        perror("Open I2C device");
        goto fail;
    }

    s->handle_ok = adxl_init(s->i2c_fd, ADXL_HANDLE_ADDR, "Handle") == 0;
    s->door_ok = adxl_init(s->i2c_fd, ADXL_DOOR_ADDR, "Door/knock") == 0;
    if (!s->handle_ok)
        printf("[센서 오류] 문고리 센서(0x%02X) 응답 없음 -> 문고리 감지 꺼짐, 2초마다 재연결 시도\n",
               ADXL_HANDLE_ADDR);
    if (!s->door_ok)
        printf("[센서 오류] 두드림 센서(0x%02X) 응답 없음 -> 두드림 감지 꺼짐, 2초마다 재연결 시도\n",
               ADXL_DOOR_ADDR);

    if (gpio_init(s) < 0)
        goto fail;

    VLOG("[SENSOR] Keep both ADXL345 boards still for 1 second; calibrating initial gravity direction...\n");
    int handle_count = 0, knock_count = 0;
    for (int i = 0; i < BASELINE_SAMPLES && (s->handle_ok || s->door_ok); i++) {
        double a[3], b[3];
        if (s->handle_ok && adxl_read(s->i2c_fd, ADXL_HANDLE_ADDR, a) == 0) {
            for (int axis = 0; axis < 3; axis++)
                handle_sum[axis] += a[axis];
            handle_count++;
        }
        if (s->door_ok && adxl_read(s->i2c_fd, ADXL_DOOR_ADDR, b) == 0) {
            for (int axis = 0; axis < 3; axis++)
                knock_sum[axis] += b[axis];
            knock_count++;
        }
        count++;
        sleep_for_ns(BASELINE_PERIOD_NS);
    }

    /* A board with no good samples is treated as offline; the poll loop reconnects it. */
    if (s->handle_ok && handle_count == 0)
        s->handle_ok = false;
    if (s->door_ok && knock_count == 0)
        s->door_ok = false;
    for (int axis = 0; axis < 3; axis++) {
        if (handle_count) {
            s->handle_gravity[axis] = handle_sum[axis] / handle_count;
            s->handle_reference[axis] = s->handle_gravity[axis];
        }
        if (knock_count)
            s->knock_gravity[axis] = knock_sum[axis] / knock_count;
    }
    s->handle_filter_ready = handle_count > 0;
    s->knock_filter_ready = knock_count > 0;
    s->handle_retry_ns = s->door_retry_ns = monotonic_now_ns() + ADXL_RETRY_NS;
    s->next_ultrasonic_trigger_ns = monotonic_now_ns();

    VLOG("[SENSOR] Initial calibration complete.\n");
    VLOG("[SENSOR] HC-SR04: TRIG=GPIO%d, ECHO=GPIO%d\n",
           GPIO_HCSR04_TRIG, GPIO_HCSR04_ECHO);
    printf("[센서] 문고리 %s / 두드림 %s / 초음파 OK / 버튼 OK\n",
           s->handle_ok ? "OK" : "꺼짐", s->door_ok ? "OK" : "꺼짐");
    printf("[대기] 초음파만 켜짐 (%.0fcm 안에 %.0f초 있으면 감시 시작)\n", ULTRASONIC_NEAR_CM, ULTRASONIC_DWELL_NS / 1e9);
    *out_system = s;
    return 0;

fail:
    sensor_system_close(s);
    return -1;
}

/* Reads one ADXL345. A few failed reads in a row mark the board offline (its detector
 * pauses); an offline board is re-initialised every ADXL_RETRY_NS. Returns true on a good sample. */
static bool adxl_service(SensorSystem *s, uint8_t address, const char *name,
                         bool *ok, unsigned *fails, uint64_t *retry_ns,
                         uint64_t now_ns, double accel[3])
{
    if (!*ok) {
        if (now_ns < *retry_ns)
            return false;
        *retry_ns = now_ns + ADXL_RETRY_NS;
        uint8_t id = 0;
        if (i2c_read_register(s->i2c_fd, address, REG_DEVID, &id) < 0 || id != 0xE5 ||
            adxl_init(s->i2c_fd, address, name) < 0)
            return false;
        *ok = true;
        *fails = 0;
        if (address == ADXL_HANDLE_ADDR)
            s->handle_filter_ready = false;   /* take a fresh reference from the next sample */
        else
            s->knock_filter_ready = false;
        printf("[센서 복구] %s 센서(0x%02X) 다시 연결됨 -> 감지 재개\n", name, address);
        fflush(stdout);
    }
    if (adxl_read(s->i2c_fd, address, accel) == 0) {
        *fails = 0;
        return true;
    }
    if (++*fails >= ADXL_FAIL_LIMIT) {
        *ok = false;
        *retry_ns = now_ns + ADXL_RETRY_NS;
        printf("[센서 오류] %s 센서(0x%02X) 응답 없음 -> %s 감지 꺼짐, 2초마다 재연결 시도\n",
               name, address, name);
        fflush(stdout);
    }
    return false;
}

int sensor_system_poll(SensorSystem *s,
                       SensorEventCallback callback,
                       void *user_data)
{
    double handle_accel[3];
    double door_accel[3];
    uint64_t now_ns;

    if (!s)
        return -1;

    now_ns = monotonic_now_ns();
    if (now_ns == 0)
        return -1;

    /* ADXL345 errors are handled per board: the ultrasonic sensor keeps running. */
    bool handle_read = adxl_service(s, ADXL_HANDLE_ADDR, "문고리", &s->handle_ok,
                                    &s->handle_fails, &s->handle_retry_ns, now_ns, handle_accel);
    bool door_read = adxl_service(s, ADXL_DOOR_ADDR, "두드림", &s->door_ok,
                                  &s->door_fails, &s->door_retry_ns, now_ns, door_accel);
    if (handle_read && !s->handle_filter_ready) {     /* (re)connected: new reference */
        memcpy(s->handle_gravity, handle_accel, sizeof(s->handle_gravity));
        memcpy(s->handle_reference, handle_accel, sizeof(s->handle_reference));
        s->handle_filter_ready = true;
        s->rotation_latched = false;
    }
    if (door_read && !s->knock_filter_ready) {
        memcpy(s->knock_gravity, door_accel, sizeof(s->knock_gravity));
        s->knock_filter_ready = true;
        s->knock_active = false;
        s->knock_quiet_since_ns = 0;
    }

    process_echo_events(s, callback, user_data);

    if (s->echo_waiting && now_ns >= s->echo_timeout_ns) {
        if (sonar_debug()) {
            printf("[초음파 측정]  반사 없음 (%s)\n", s->echo_rise_ns ? "너무 멀거나 신호 끊김" : "ECHO 신호 안 옴");
            fflush(stdout);
        }
        s->echo_waiting = false;
        s->echo_rise_ns = 0;
    }

    /* 대기 모드: no near reading (missed or far) for more than 1 s -> restart the 3-s count. */
    if (!s->presence_active && s->presence_candidate_since_ns != 0 &&
        s->last_near_ns != 0 && now_ns > s->last_near_ns &&
        now_ns - s->last_near_ns > ULTRASONIC_GRACE_NS)
        ultrasonic_candidate_reset(s, 0.0, now_ns);

    if (!s->presence_active)
        trigger_ultrasonic(s, now_ns);   /* 감시 모드에서는 초음파 끔 */

    if (handle_read)
        update_rotation_detector(s, handle_accel, callback, user_data, now_ns);
    if (door_read)
        update_knock_detector(s, door_accel, callback, user_data, now_ns);

    return 0;
}

int sensor_system_presence_active(const SensorSystem *s)
{
    return s && s->presence_active;
}

void sensor_system_end_presence(SensorSystem *s, const char *reason,
                                SensorEventCallback callback, void *user_data)
{
    if (!s || !s->presence_active)
        return;
    printf("\n[감시 종료] %s\n", reason ? reason : "");
    fflush(stdout);
    presence_set(s, false, 0.0, callback, user_data);
}

void sensor_system_close(SensorSystem *s)
{
    if (!s)
        return;
    gpio_close(s);
    if (s->i2c_fd >= 0)
        close(s->i2c_fd);
    free(s);
}
