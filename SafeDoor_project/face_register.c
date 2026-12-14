#define _DEFAULT_SOURCE /* flock, mkdtemp-style helpers */
#include "face_register.h"
#include "config.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FACE_PATH_MAX 512

static pthread_mutex_t face_mutex = PTHREAD_MUTEX_INITIALIZER;

static int is_image_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || name[0] == '.')
        return 0;
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 ||
           strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0 ||
           strcasecmp(dot, ".webp") == 0;
}

static int count_photos(const char *dir_path)
{
    DIR *dir = opendir(dir_path);
    struct dirent *entry;
    int count = 0;
    if (!dir)
        return 0;
    while ((entry = readdir(dir)) != NULL)
        if (is_image_name(entry->d_name))
            count++;
    closedir(dir);
    return count;
}

static int ensure_dir(const char *path)
{
    if (mkdir(path, 0700) == 0 || errno == EEXIST)
        return 0;
    fprintf(stderr, "[FACE] mkdir %s: %s\n", path, strerror(errno));
    return -1;
}

int face_name_valid(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    if (n == 0 || n > 32)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '-')
            return 0;
    return 1;
}

int face_download_temp_path(char *out, size_t out_size)
{
    static unsigned counter = 0;
    char photos[FACE_PATH_MAX];
    snprintf(photos, sizeof(photos), "%s/registration_photos", FACE_DIR);
    if (ensure_dir(photos) < 0)
        return -1;
    int n = snprintf(out, out_size, "%s/.tg_download_%ld_%u.part",
                     photos, (long)getpid(), __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED));
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

int face_store_photo(const char *name, const char *temp_path, int *photo_count)
{
    char dir[FACE_PATH_MAX];
    char path[FACE_PATH_MAX + 64];
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm_now;
    int result = -1;

    if (!face_name_valid(name))
        return -1;
    snprintf(dir, sizeof(dir), "%s/registration_photos/%s", FACE_DIR, name);
    localtime_r(&now, &tm_now);
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm_now);

    pthread_mutex_lock(&face_mutex);
    if (ensure_dir(dir) == 0) {
        /* tg_<time>_<n>.jpg - pick the first free name */
        for (int i = 0; i < 100; i++) {
            snprintf(path, sizeof(path), "%s/tg_%s_%02d.jpg", dir, stamp, i);
            if (access(path, F_OK) != 0) {
                if (rename(temp_path, path) == 0) {
                    if (photo_count)
                        *photo_count = count_photos(dir);
                    result = 0;
                } else {
                    fprintf(stderr, "[FACE] rename: %s\n", strerror(errno));
                }
                break;
            }
        }
    }
    pthread_mutex_unlock(&face_mutex);

    if (result != 0)
        unlink(temp_path);
    return result;
}

/* Runs the Python script, collecting its output. Returns exit code, -1 on failure. */
static int run_script(const char *name, int overwrite, char *output, size_t output_size)
{
    char script[FACE_PATH_MAX];
    int pipe_fd[2];
    size_t used = 0;
    pid_t pid;
    int status = 0;
    time_t deadline = time(NULL) + FACE_REGISTER_TIMEOUT_SEC;

    output[0] = '\0';
    snprintf(script, sizeof(script), "%s/register_faces.py", FACE_DIR);
    if (pipe(pipe_fd) < 0)
        return -1;

    pid = fork();
    if (pid < 0) {
        close(pipe_fd[0]);
        close(pipe_fd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipe_fd[1], STDOUT_FILENO);
        dup2(pipe_fd[1], STDERR_FILENO);
        close(pipe_fd[0]);
        close(pipe_fd[1]);
        if (overwrite)
            execl(FACE_PYTHON, FACE_PYTHON, "-u", script, "--name", name, "--overwrite", (char *)NULL);
        else
            execl(FACE_PYTHON, FACE_PYTHON, "-u", script, "--name", name, (char *)NULL);
        perror("exec register_faces.py");
        _exit(127);
    }
    close(pipe_fd[1]);

    for (;;) {
        struct pollfd pfd = {.fd = pipe_fd[0], .events = POLLIN};
        int left = (int)(deadline - time(NULL));
        if (left <= 0) {
            fprintf(stderr, "[FACE] register_faces.py timed out; killing\n");
            kill(pid, SIGKILL);
            break;
        }
        int rc = poll(&pfd, 1, left * 1000);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            continue;
        char buffer[512];
        ssize_t n = read(pipe_fd[0], buffer, sizeof(buffer));
        if (n <= 0)
            break; /* EOF: script finished */
        if (used + 1 < output_size) {
            size_t copy = (size_t)n < output_size - used - 1 ? (size_t)n : output_size - used - 1;
            memcpy(output + used, buffer, copy);
            used += copy;
            output[used] = '\0';
        }
    }
    close(pipe_fd[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void summarize(const char *name, int exit_code, const char *output,
                      int photos, char *summary, size_t summary_size)
{
    int ok = 0, skip = 0;
    const char *last_error = NULL;
    for (const char *line = output; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (strncmp(line, "OK:", 3) == 0)
            ok++;
        else if (strncmp(line, "SKIP:", 5) == 0)
            skip++;
        const char *err = strstr(line, "error: ");
        if (err && (!strchr(line, '\n') || err < strchr(line, '\n')))
            last_error = err + 7;
    }

    if (exit_code == 0) {
        snprintf(summary, summary_size, "%s 등록 완료: 사진 %d장 중 %d장 사용%s",
                 name, ok + skip, ok, skip ? " (얼굴이 1명으로 안 잡힌 사진은 제외)" : "");
        return;
    }
    if (last_error && strstr(last_error, "Registration exists"))
        snprintf(summary, summary_size,
                 "%s 은(는) 이미 등록돼 있습니다. 덮어쓰려면: /register %s overwrite", name, name);
    else if (last_error && strstr(last_error, "Photo folder missing"))
        snprintf(summary, summary_size,
                 "%s 사진이 없습니다. 먼저 캡션에 '%s'를 적어 사진을 보내주세요.", name, name);
    else if (last_error && (strstr(last_error, "usable photos") || strstr(last_error, "No photos")))
        snprintf(summary, summary_size,
                 "%s 등록 실패: 얼굴이 제대로 나온 사진이 %d장뿐입니다 (5장 이상 필요, 저장된 사진 %d장). "
                 "정면 얼굴 사진을 더 보내주세요.", name, ok, photos);
    else
        snprintf(summary, summary_size, "%s 등록 실패: %.200s", name,
                 last_error ? last_error : (exit_code < 0 ? "스크립트 실행 오류" : "알 수 없는 오류"));
    /* trim trailing newline from copied error text */
    size_t n = strlen(summary);
    while (n > 0 && (summary[n - 1] == '\n' || summary[n - 1] == '\r'))
        summary[--n] = '\0';
}

int face_register_run(const char *name, int overwrite, char *summary, size_t summary_size)
{
    char db_dir[FACE_PATH_MAX];
    char lock_path[FACE_PATH_MAX + 16];
    char photos_dir[FACE_PATH_MAX];
    char output[8192];
    int lock_fd;
    int exit_code;
    int photos;

    if (!face_name_valid(name)) {
        snprintf(summary, summary_size, "이름은 영어, 숫자, _ , - 만 쓸 수 있습니다 (최대 32자).");
        return -1;
    }
    snprintf(db_dir, sizeof(db_dir), "%s/face_db", FACE_DIR);
    snprintf(lock_path, sizeof(lock_path), "%s/.lock", db_dir);
    snprintf(photos_dir, sizeof(photos_dir), "%s/registration_photos/%s", FACE_DIR, name);

    /* Lock order: face_mutex -> face_db flock */
    pthread_mutex_lock(&face_mutex);
    ensure_dir(db_dir);
    lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX) < 0) {
        snprintf(summary, summary_size, "%s 등록 실패: 얼굴 DB 잠금 오류", name);
        if (lock_fd >= 0)
            close(lock_fd);
        pthread_mutex_unlock(&face_mutex);
        return -1;
    }

    photos = count_photos(photos_dir);
    exit_code = run_script(name, overwrite, output, sizeof(output));

    flock(lock_fd, LOCK_UN);
    close(lock_fd);
    pthread_mutex_unlock(&face_mutex);

    printf("[FACE] register %s -> exit %d\n%s", name, exit_code, output);
    fflush(stdout);
    summarize(name, exit_code, output, photos, summary, summary_size);
    return exit_code == 0 ? 0 : -1;
}

void face_list(char *out, size_t out_size)
{
    char db_dir[FACE_PATH_MAX];
    char photos_root[FACE_PATH_MAX];
    size_t used = 0;
    DIR *dir;
    struct dirent *entry;

    snprintf(db_dir, sizeof(db_dir), "%s/face_db", FACE_DIR);
    snprintf(photos_root, sizeof(photos_root), "%s/registration_photos", FACE_DIR);
    out[0] = '\0';

    pthread_mutex_lock(&face_mutex);
    used += (size_t)snprintf(out + used, out_size - used, "등록된 얼굴:");
    dir = opendir(db_dir);
    int registered = 0;
    if (dir) {
        while ((entry = readdir(dir)) != NULL && used < out_size) {
            size_t len = strlen(entry->d_name);
            if (len > 4 && strcmp(entry->d_name + len - 4, ".npy") == 0) {
                used += (size_t)snprintf(out + used, out_size - used, "\n- %.*s",
                                         (int)(len - 4), entry->d_name);
                registered++;
            }
        }
        closedir(dir);
    }
    if (!registered && used < out_size)
        used += (size_t)snprintf(out + used, out_size - used, " 없음");

    if (used < out_size)
        used += (size_t)snprintf(out + used, out_size - used, "\n\n사진 폴더 (등록 대기 포함):");
    dir = opendir(photos_root);
    if (dir) {
        while ((entry = readdir(dir)) != NULL && used < out_size) {
            char sub[FACE_PATH_MAX + 300];
            if (entry->d_name[0] == '.' || !face_name_valid(entry->d_name))
                continue;
            snprintf(sub, sizeof(sub), "%s/%s", photos_root, entry->d_name);
            struct stat st;
            if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode))
                used += (size_t)snprintf(out + used, out_size - used, "\n- %s: %d장",
                                         entry->d_name, count_photos(sub));
        }
        closedir(dir);
    }
    pthread_mutex_unlock(&face_mutex);
}

void face_notify_reload(void)
{
    const char *json = "{\"type\":\"reload_faces\"}";
    struct sockaddr_in dst;
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(VISION_UDP_PORT);
    inet_pton(AF_INET, VISION_UDP_HOST, &dst.sin_addr);
    if (sendto(sock, json, strlen(json), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0)
        fprintf(stderr, "[FACE] reload notify failed: %s\n", strerror(errno));
    close(sock);
}
