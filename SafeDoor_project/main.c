#define _POSIX_C_SOURCE 200809L
#include "processes.h"
#include "config.h"
#include "console.h"

#include <stdio.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/msg.h>
#include <sys/wait.h>

/* Child watch: P3 (parent) reports at once when P1/P2/P4 exits unexpectedly. */
static volatile pid_t g_children[3] = {-1, -1, -1};
static volatile sig_atomic_t g_stopping = 0;
static const char *const g_exit_msg[3] = {
    "\n[MAIN] ⚠ P4 logger 프로세스가 종료됐습니다 (로그·텔레그램·스피커 중단). 터미널의 오류를 확인하고 다시 실행하세요.\n",
    "\n[MAIN] ⚠ P1 vision 프로세스가 종료됐습니다 (카메라 판단 중단). 터미널의 오류를 확인하고 다시 실행하세요.\n",
    "\n[MAIN] ⚠ P2 sensor 프로세스가 종료됐습니다 (초음파·버튼·가속도 감지 중단). 터미널의 [P2 SENSOR] 오류를 확인하고 다시 실행하세요.\n",
};

static void on_child_exit(int signo)
{
    int saved_errno = errno;
    pid_t pid;
    (void)signo;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
        for (int i = 0; i < 3; i++) {
            if (g_children[i] == pid) {
                g_children[i] = -1;
                if (!g_stopping) {
                    const char *m = g_exit_msg[i];
                    size_t n = 0;
                    while (m[n])
                        n++;
                    ssize_t w = write(STDERR_FILENO, m, n);   /* async-signal-safe */
                    (void)w;
                }
            }
        }
    }
    errno = saved_errno;
}

static pid_t start_child(void (*entry)(int), int queue_id, const char *name)
{
    fflush(stdout); /* avoid children re-printing buffered output */
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0) {
        (void)name;
        signal(SIGCHLD, SIG_DFL);   /* P1/P4 wait for their own children (Python, TTS) */
        entry(queue_id);
        _exit(0);
    }
    VLOG("[MAIN] Started %s process (PID %ld)\n", name, (long)pid);
    return pid;
}

static void stop_and_reap(volatile pid_t *children, size_t count)
{
    g_stopping = 1;
    for (size_t i = 0; i < count; i++) {
        if (children[i] > 0)
            kill(children[i], SIGTERM);
    }
    for (size_t i = 0; i < count; i++) {
        if (children[i] > 0) {
            while (waitpid(children[i], NULL, 0) < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            children[i] = -1;
        }
    }
}

int main(void)
{
    int queue_id;
    volatile pid_t *children = g_children;
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_child_exit;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);

    printf("\n================ SafeDoor ================\n");
    printf(" [대기]  초음파만 켜짐\n");
    printf("   -> %.0fcm 안에 %.0f초 있으면\n", ULTRASONIC_NEAR_CM, ULTRASONIC_DWELL_NS / 1e9);
    printf(" [감시]  초음파 끔 / 문고리·두드림·버튼·카메라 켬\n");
    printf("   -> 카메라에 사람이 10초 안 보이면\n");
    printf(" [대기]  로 돌아감\n");
    printf(" 자세한 개발용 로그: SAFEDOOR_VERBOSE=1 ./safedoor\n");
    printf("==========================================\n\n");
    fflush(stdout);

    queue_id = msgget(IPC_PRIVATE, IPC_CREAT | SYSV_QUEUE_PERMISSIONS);
    if (queue_id < 0) {
        perror("Create System V message queue");
        return 1;
    }

    /* Start P4 first so logs can be consumed as soon as events arrive. */
    children[0] = start_child(run_logger_process, queue_id, "P4 logger");
    if (children[0] < 0)
        goto startup_fail;

    /* P1 runs the Python camera program and relays P3 events to it. */
    children[1] = start_child(run_vision_process, queue_id, "P1 vision");
    if (children[1] < 0)
        goto startup_fail;

    /* P2 owns the physical sensors and button in one process. */
    children[2] = start_child(run_sensor_process, queue_id, "P2 sensor");
    if (children[2] < 0)
        goto startup_fail;

    printf("[시작] 준비 중... (카메라·센서 초기화, 종료는 Ctrl+C)\n");
    fflush(stdout);

    /* P3 decision loop runs in the parent: total project processes = P1..P4. */
    run_decision_process(queue_id);

    printf("\n[종료] 정리 중...\n");
    stop_and_reap(children, 3);

    if (msgctl(queue_id, IPC_RMID, NULL) < 0)
        perror("Remove message queue");

    printf("[종료] SafeDoor 종료. 기록 파일: %s\n", LOG_FILE_PATH);
    return 0;

startup_fail:
    stop_and_reap(children, 3);
    (void)msgctl(queue_id, IPC_RMID, NULL);
    fprintf(stderr, "[MAIN] Startup failed; resources cleaned up.\n");
    return 1;
}
