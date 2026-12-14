#define _POSIX_C_SOURCE 200809L
#include "telegram.h"
#include "face_register.h"
#include "phone_commands.h"
#include "config.h"
#include "console.h"

#include <curl/curl.h>
#include <json-c/json.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>

#define TELEGRAM_TOKEN_MAX 256
#define TELEGRAM_CHAT_ID_MAX 96
#define TELEGRAM_API_BASE_MAX 160
#define TELEGRAM_RESPONSE_MAX (1024U * 1024U)
#define TELEGRAM_POLL_TIMEOUT_SEC 5
#define TELEGRAM_CURL_TIMEOUT_MS 10000L
#define TELEGRAM_CONNECT_TIMEOUT_MS 4000L
#define TELEGRAM_MIN_SEND_GAP_NS 1100000000ULL
#define TELEGRAM_BATCH_WINDOW_NS 5000000000ULL /* 첫 이벤트 후 5초 동안 모아서 한 번에 전송 */
#define TELEGRAM_BATCH_POLL_NS 100000000ULL

/* 5초 동안 들어온 알림 이벤트 횟수 */
struct EventBatch {
    unsigned knock;
    unsigned strong_knock;
    unsigned repeated_knock;
    unsigned handle_rotation;
    unsigned button;
    int64_t first_sec;
    int64_t last_sec;
    uint64_t first_monotonic_ns;
};

struct TelegramClient {
    char token[TELEGRAM_TOKEN_MAX];
    char chat_id[TELEGRAM_CHAT_ID_MAX];
    char api_base[TELEGRAM_API_BASE_MAX];
    int enabled;
    int curl_initialized;

    int64_t update_offset;
    pthread_t receiver_thread;
    int receiver_started;
    atomic_bool stop_receiver;

    pthread_mutex_t send_mutex;
    uint64_t last_send_monotonic_ns;

    /* Telegram sends an album as separate messages; only the first has a caption.
     * Used only by the receiver thread, so no lock is needed. */
    char last_media_group[64];
    char last_media_group_name[40];

    pthread_mutex_t batch_mutex;
    struct EventBatch batch;
    pthread_t batch_thread;
    int batch_started;
    atomic_bool stop_batch;
};

struct ResponseBuffer {
    char *data;
    size_t length;
    size_t capacity;
    int overflow;
};

static uint64_t monotonic_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
    struct timespec req;
    req.tv_sec = (time_t)(ns / 1000000000ULL);
    req.tv_nsec = (long)(ns % 1000000000ULL);
    while (nanosleep(&req, &req) < 0 && errno == EINTR) {
    }
}

static char *trim(char *text)
{
    char *end;
    /* Accept UTF-8 BOM often added by Windows text editors. */
    if (strlen(text) >= 3 &&
        (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF)
        text += 3;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
        text++;
    end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t' ||
                          end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';
    return text;
}

/* Environment variables override values in .env. No secret is printed. */
static int read_setting(const char *key, char *out, size_t out_size)
{
    const char *environment_value = getenv(key);
    FILE *fp;
    char *line = NULL;
    size_t line_capacity = 0;
    ssize_t line_length;
    int found = 0;

    if (!key || !out || out_size == 0)
        return -1;

    out[0] = '\0';
    if (environment_value && environment_value[0] != '\0') {
        if (snprintf(out, out_size, "%s", environment_value) >= (int)out_size)
            return -1;
        return 1;
    }

    fp = fopen(".env", "r");
    if (!fp)
        return 0;

    while ((line_length = getline(&line, &line_capacity, fp)) >= 0) {
        char *entry = trim(line);
        char *equals;
        char *value;
        size_t key_length = strlen(key);
        (void)line_length;

        if (strncmp(entry, "export ", 7) == 0)
            entry = trim(entry + 7);
        if (*entry == '\0' || *entry == '#')
            continue;

        equals = strchr(entry, '=');
        if (!equals)
            continue;
        *equals = '\0';
        if (strcmp(trim(entry), key) != 0)
            continue;

        value = trim(equals + 1);
        if ((*value == '\'' || *value == '"') &&
            strlen(value) >= 2 && value[strlen(value) - 1] == *value) {
            value[strlen(value) - 1] = '\0';
            value++;
        } else {
            char *comment = strchr(value, '#');
            if (comment && (comment == value || comment[-1] == ' ' || comment[-1] == '\t'))
                *comment = '\0';
            value = trim(value);
        }

        if (snprintf(out, out_size, "%s", value) >= (int)out_size) {
            found = -1;
            break;
        }
        found = 1;
        (void)key_length;
        break;
    }

    free(line);
    fclose(fp);
    return found;
}

static size_t response_write_callback(char *contents, size_t size,
                                      size_t count, void *user_data)
{
    struct ResponseBuffer *buffer = user_data;
    size_t bytes;
    size_t needed;
    char *new_data;

    if (size != 0 && count > SIZE_MAX / size)
        return 0;
    bytes = size * count;
    if (bytes == 0)
        return 0;
    if (buffer->length > TELEGRAM_RESPONSE_MAX - bytes) {
        buffer->overflow = 1;
        return 0;
    }

    needed = buffer->length + bytes + 1;
    if (needed > buffer->capacity) {
        size_t new_capacity = buffer->capacity ? buffer->capacity : 4096;
        while (new_capacity < needed)
            new_capacity *= 2;
        new_data = realloc(buffer->data, new_capacity);
        if (!new_data)
            return 0;
        buffer->data = new_data;
        buffer->capacity = new_capacity;
    }

    memcpy(buffer->data + buffer->length, contents, bytes);
    buffer->length += bytes;
    buffer->data[buffer->length] = '\0';
    return bytes;
}

static int build_api_url(const TelegramClient *client,
                         const char *method,
                         const char *query,
                         char *url, size_t url_size)
{
    int written;
    if (query && query[0])
        written = snprintf(url, url_size, "%s/bot%s/%s?%s",
                           client->api_base, client->token, method, query);
    else
        written = snprintf(url, url_size, "%s/bot%s/%s",
                           client->api_base, client->token, method);
    return (written < 0 || (size_t)written >= url_size) ? -1 : 0;
}

/* Performs one HTTPS request and parses Telegram's JSON response. */
static int api_request(TelegramClient *client,
                       const char *method,
                       const char *query,
                       const char *post_json,
                       long timeout_ms,
                       json_object **out_root)
{
    CURL *curl = NULL;
    CURLcode curl_result;
    long http_status = 0;
    char url[TELEGRAM_API_BASE_MAX + TELEGRAM_TOKEN_MAX + 256];
    char curl_error[CURL_ERROR_SIZE] = {0};
    struct ResponseBuffer response = {0};
    struct curl_slist *headers = NULL;
    json_object *root = NULL;
    json_object *ok_value = NULL;
    json_object *description = NULL;
    int result = -1;

    if (out_root)
        *out_root = NULL;
    if (build_api_url(client, method, query, url, sizeof(url)) < 0) {
        fprintf(stderr, "[TELEGRAM] API URL is too long\n");
        return -1;
    }

    curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "[TELEGRAM] curl_easy_init failed\n");
        goto cleanup;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, TELEGRAM_CONNECT_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, response_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SafeDoor-C/1.0");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    if (post_json) {
        headers = curl_slist_append(headers, "Content-Type: application/json");
        if (!headers) {
            fprintf(stderr, "[TELEGRAM] Cannot allocate HTTP headers\n");
            goto cleanup;
        }
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_json);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(post_json));
    }

    curl_result = curl_easy_perform(curl);
    if (curl_result != CURLE_OK) {
        fprintf(stderr, "[TELEGRAM] HTTP request failed: %s%s%s\n",
                curl_error[0] ? curl_error : curl_easy_strerror(curl_result),
                response.overflow ? " (response too large)" : "",
                "");
        goto cleanup;
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    if (http_status < 200 || http_status >= 300) {
        fprintf(stderr, "[TELEGRAM] HTTP status %ld\n", http_status);
        if (response.data) {
            root = json_tokener_parse(response.data);
            if (root && json_object_object_get_ex(root, "description", &description))
                fprintf(stderr, "[TELEGRAM] %s\n", json_object_get_string(description));
        }
        goto cleanup;
    }

    if (!response.data) {
        fprintf(stderr, "[TELEGRAM] Empty API response\n");
        goto cleanup;
    }

    root = json_tokener_parse(response.data);
    if (!root || !json_object_object_get_ex(root, "ok", &ok_value) ||
        !json_object_get_boolean(ok_value)) {
        if (root && json_object_object_get_ex(root, "description", &description))
            fprintf(stderr, "[TELEGRAM] API error: %s\n", json_object_get_string(description));
        else
            fprintf(stderr, "[TELEGRAM] Invalid API JSON response\n");
        goto cleanup;
    }

    if (out_root) {
        *out_root = root;
        root = NULL;
    }
    result = 0;

cleanup:
    if (root)
        json_object_put(root);
    if (headers)
        curl_slist_free_all(headers);
    if (curl)
        curl_easy_cleanup(curl);
    free(response.data);
    return result;
}

static int get_updates(TelegramClient *client, int64_t offset,
                       int timeout_seconds, json_object **out_root)
{
    char query[160];
    snprintf(query, sizeof(query),
             "offset=%lld&timeout=%d&limit=100&allowed_updates=%%5B%%22message%%22%%5D",
             (long long)offset, timeout_seconds);
    return api_request(client, "getUpdates", query, NULL,
                       (long)(timeout_seconds + 5) * 1000L, out_root);
}

static void skip_old_updates(TelegramClient *client)
{
    json_object *root = NULL;
    json_object *result_array = NULL;

    /* Negative offset requests the most recent update and discards older backlog. */
    if (get_updates(client, -1, 0, &root) < 0) {
        fprintf(stderr, "[TELEGRAM] Could not clear old messages; receiver will continue from offset 0.\n");
        client->update_offset = 0;
        return;
    }

    client->update_offset = 0;
    if (json_object_object_get_ex(root, "result", &result_array) &&
        json_object_is_type(result_array, json_type_array)) {
        size_t length = json_object_array_length(result_array);
        if (length > 0) {
            json_object *last = json_object_array_get_idx(result_array, length - 1);
            json_object *id_value = NULL;
            if (last && json_object_object_get_ex(last, "update_id", &id_value))
                client->update_offset = json_object_get_int64(id_value) + 1;
        }
    }
    json_object_put(root);
}

static bool message_chat_is_allowed(json_object *message,
                                    const char *allowed_chat_id)
{
    json_object *chat = NULL;
    json_object *id = NULL;
    const char *id_text;
    char id_buffer[64];

    if (!json_object_object_get_ex(message, "chat", &chat) ||
        !json_object_object_get_ex(chat, "id", &id))
        return false;

    if (json_object_is_type(id, json_type_string)) {
        id_text = json_object_get_string(id);
    } else if (json_object_is_type(id, json_type_int)) {
        snprintf(id_buffer, sizeof(id_buffer), "%lld",
                 (long long)json_object_get_int64(id));
        id_text = id_buffer;
    } else {
        return false;
    }

    return id_text && strcmp(id_text, allowed_chat_id) == 0;
}

static int send_text(TelegramClient *client, const char *message);

/* ───────────── 얼굴 등록 (텔레그램 사진 + 캡션 이름) ───────────── */

struct FileSink {
    FILE *fp;
    long total;
};

static size_t file_write_callback(char *contents, size_t size, size_t count, void *user_data)
{
    struct FileSink *sink = user_data;
    size_t bytes = size * count;
    if (sink->total + (long)bytes > FACE_PHOTO_MAX_BYTES)
        return 0;
    sink->total += (long)bytes;
    return fwrite(contents, 1, bytes, sink->fp);
}

static int download_file(TelegramClient *client, const char *remote_path, const char *local_path)
{
    char url[TELEGRAM_API_BASE_MAX + TELEGRAM_TOKEN_MAX + 512];
    struct FileSink sink = {0};
    CURL *curl;
    CURLcode rc;
    long http_status = 0;

    if (snprintf(url, sizeof(url), "%s/file/bot%s/%s", client->api_base, client->token,
                 remote_path) >= (int)sizeof(url))
        return -1;
    sink.fp = fopen(local_path, "wb");
    if (!sink.fp)
        return -1;
    curl = curl_easy_init();
    if (!curl) {
        fclose(sink.fp);
        unlink(local_path);
        return -1;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, TELEGRAM_CONNECT_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    curl_easy_cleanup(curl);
    if (fclose(sink.fp) != 0)
        rc = CURLE_WRITE_ERROR;
    if (rc != CURLE_OK || http_status != 200 || sink.total == 0) {
        fprintf(stderr, "[TELEGRAM] Photo download failed (%s, HTTP %ld)\n",
                curl_easy_strerror(rc), http_status);
        unlink(local_path);
        return -1;
    }
    return 0;
}

/* getFile -> Telegram server path of an uploaded file */
static int get_remote_file_path(TelegramClient *client, const char *file_id, char *out, size_t out_size)
{
    char query[512];
    json_object *root = NULL, *result = NULL, *path = NULL;
    char *escaped = curl_easy_escape(NULL, file_id, 0);
    int ok = -1;

    if (!escaped)
        return -1;
    snprintf(query, sizeof(query), "file_id=%s", escaped);
    curl_free(escaped);
    if (api_request(client, "getFile", query, NULL, 10000L, &root) == 0 &&
        json_object_object_get_ex(root, "result", &result) &&
        json_object_object_get_ex(result, "file_path", &path) &&
        snprintf(out, out_size, "%s", json_object_get_string(path)) < (int)out_size)
        ok = 0;
    if (root)
        json_object_put(root);
    return ok;
}

/* First word of text (after optional leading spaces) into out. */
static void first_word(const char *text, char *out, size_t out_size)
{
    size_t n = 0;
    while (text && isspace((unsigned char)*text))
        text++;
    while (text && *text && !isspace((unsigned char)*text) && n + 1 < out_size)
        out[n++] = *text++;
    out[n] = '\0';
}

static void handle_photo(TelegramClient *client, json_object *message)
{
    json_object *photos = NULL, *document = NULL, *caption = NULL, *group = NULL, *value = NULL;
    const char *file_id = NULL;
    char name[40] = "";
    char reply[512];
    char remote[256];
    char temp[600];
    int count = 0;

    if (json_object_object_get_ex(message, "photo", &photos) &&
        json_object_is_type(photos, json_type_array) && json_object_array_length(photos) > 0) {
        json_object *largest = json_object_array_get_idx(photos, json_object_array_length(photos) - 1);
        if (json_object_object_get_ex(largest, "file_id", &value))
            file_id = json_object_get_string(value);
    } else if (json_object_object_get_ex(message, "document", &document)) {
        /* Photo sent as a file (uncompressed) */
        if (!json_object_object_get_ex(document, "mime_type", &value) ||
            strncmp(json_object_get_string(value), "image/", 6) != 0)
            return;
        if (json_object_object_get_ex(document, "file_size", &value) &&
            json_object_get_int64(value) > FACE_PHOTO_MAX_BYTES) {
            send_text(client, "사진이 너무 큽니다 (20MB 이하).");
            return;
        }
        if (json_object_object_get_ex(document, "file_id", &value))
            file_id = json_object_get_string(value);
    }
    if (!file_id)
        return;

    if (json_object_object_get_ex(message, "caption", &caption))
        first_word(json_object_get_string(caption), name, sizeof(name));
    const char *group_id = json_object_object_get_ex(message, "media_group_id", &group)
                               ? json_object_get_string(group) : NULL;
    if (name[0] && group_id) {
        snprintf(client->last_media_group, sizeof(client->last_media_group), "%s", group_id);
        snprintf(client->last_media_group_name, sizeof(client->last_media_group_name), "%s", name);
    } else if (!name[0] && group_id && strcmp(group_id, client->last_media_group) == 0) {
        snprintf(name, sizeof(name), "%s", client->last_media_group_name);
    }

    if (!name[0]) {
        send_text(client, "얼굴 등록 사진이면 캡션에 이름을 적어서 보내주세요 (예: jua).");
        return;
    }
    if (!face_name_valid(name)) {
        snprintf(reply, sizeof(reply), "'%.40s' 은(는) 쓸 수 없는 이름입니다. 영어, 숫자, _ , - 만 가능합니다.", name);
        send_text(client, reply);
        return;
    }

    /* Download outside the face lock (network I/O), then move it in under the lock. */
    if (get_remote_file_path(client, file_id, remote, sizeof(remote)) < 0 ||
        face_download_temp_path(temp, sizeof(temp)) < 0 ||
        download_file(client, remote, temp) < 0 ||
        face_store_photo(name, temp, &count) < 0) {
        snprintf(reply, sizeof(reply), "%s 사진 저장 실패. 다시 보내주세요.", name);
        send_text(client, reply);
        return;
    }
    printf("[얼굴 등록] %s 사진 저장 (%d장)\n", name, count);
    fflush(stdout);
    if (count >= 5)
        snprintf(reply, sizeof(reply), "%s 사진 저장 (%d장). 등록하려면: /register %s", name, count, name);
    else
        snprintf(reply, sizeof(reply), "%s 사진 저장 (%d/5장)", name, count);
    send_text(client, reply);
}

static void handle_command(TelegramClient *client, const char *text)
{
    char copy[256], reply[2048];
    char *save = NULL;
    const char *command, *name, *option;

    /* "/register@MyBot jua overwrite" -> command="/register", name="jua", option="overwrite" */
    snprintf(copy, sizeof(copy), "%s", text);
    command = strtok_r(copy, " \t\r\n", &save);
    name = strtok_r(NULL, " \t\r\n", &save);
    option = strtok_r(NULL, " \t\r\n", &save);
    if (!command)
        return;
    char *at = strchr(command, '@');
    if (at)
        *at = '\0';
    if (!name)
        name = "";
    if (!option)
        option = "";

    if (strcmp(command, "/register") == 0) {
        if (!name[0]) {
            send_text(client, "사용법: /register 이름  (덮어쓰기: /register 이름 overwrite)");
            return;
        }
        int overwrite = strcmp(option, "overwrite") == 0;
        snprintf(reply, sizeof(reply), "%.40s 등록 중...", name);
        send_text(client, reply);
        if (face_register_run(name, overwrite, reply, sizeof(reply)) == 0) {
            face_notify_reload();
            strncat(reply, "\n카메라에 바로 적용했습니다.", sizeof(reply) - strlen(reply) - 1);
        }
        send_text(client, reply);
    } else if (strcmp(command, "/say") == 0) {
        /* whole rest of the message, not just one word: "/say 택배는 문 앞에 두세요" */
        const char *sentence = strchr(text, ' ');
        while (sentence && (*sentence == ' ' || *sentence == '\t'))
            sentence++;
        if (!sentence || !*sentence) {
            send_text(client, "사용법: /say 스피커로 말할 문장");
            return;
        }
        if (strlen(sentence) > PHONE_SAY_MAX_CHARS) {
            send_text(client, "문장이 너무 깁니다 (한글 약 160자까지).");
            return;
        }
        if (phone_say(sentence) == 0) {
            snprintf(reply, sizeof(reply), "🔊 스피커로 말합니다: %.500s", sentence);
            send_text(client, reply);
        } else {
            send_text(client, "스피커 전달 실패");
        }
    } else if (strcmp(command, "/live") == 0) {
        int on = strcmp(name, "off") != 0;
        if (phone_live(on) == 0)
            send_text(client, on ? "📹 카메라를 켜는 중... 잠시 후 링크를 보내드립니다."
                                 : "📹 실시간 보기를 끕니다.");
        else
            send_text(client, "카메라 전달 실패");
    } else if (strcmp(command, "/faces") == 0) {
        face_list(reply, sizeof(reply));
        send_text(client, reply);
    } else if (strcmp(command, "/help") == 0 || strcmp(command, "/start") == 0) {
        send_text(client,
                  "얼굴 등록 방법\n"
                  "1. 얼굴 사진을 보낼 때 캡션에 이름 입력 (예: jua). 여러 장을 한 번에 보내도 됩니다.\n"
                  "2. 5장 이상 모이면 /register 이름\n"
                  "   이미 있는 이름을 바꾸려면 /register 이름 overwrite\n"
                  "/faces 등록된 얼굴과 사진 수 보기\n"
                  "\n"
                  "/say 문장  스피커로 말하기 (예: /say 택배는 문 앞에 두고 가세요)\n"
                  "/live  카메라 실시간 보기 링크 받기 (/live off 끄기)");
    }
}

static void process_updates(TelegramClient *client, json_object *root)
{
    json_object *updates = NULL;
    if (!json_object_object_get_ex(root, "result", &updates) ||
        !json_object_is_type(updates, json_type_array))
        return;

    size_t count = json_object_array_length(updates);
    for (size_t i = 0; i < count; i++) {
        json_object *update = json_object_array_get_idx(updates, i);
        json_object *update_id_object = NULL;
        json_object *message = NULL;
        json_object *text_object = NULL;

        if (json_object_object_get_ex(update, "update_id", &update_id_object)) {
            int64_t id = json_object_get_int64(update_id_object);
            if (id >= client->update_offset)
                client->update_offset = id + 1;
        }

        if (!json_object_object_get_ex(update, "message", &message) ||
            !message_chat_is_allowed(message, client->chat_id))
            continue;

        if (!json_object_object_get_ex(message, "text", &text_object)) {
            handle_photo(client, message); /* face registration photo (caption = name) */
            continue;
        }

        const char *text = json_object_get_string(text_object);
        if (text && text[0]) {
            printf("[텔레그램 수신] %s\n", text);
            fflush(stdout);
            if (text[0] == '/')
                handle_command(client, text);
        }
    }
}

static void *receiver_thread_main(void *argument)
{
    TelegramClient *client = argument;

    VLOG("[TELEGRAM] Incoming message receiver started (authorized chat only).\n");
    fflush(stdout);

    while (!atomic_load(&client->stop_receiver)) {
        json_object *root = NULL;
        if (get_updates(client, client->update_offset,
                        TELEGRAM_POLL_TIMEOUT_SEC, &root) < 0) {
            if (atomic_load(&client->stop_receiver))
                break;
            fprintf(stderr, "[TELEGRAM] getUpdates failed; retrying in 2 seconds.\n");
            sleep_ns(2000000000ULL);
            continue;
        }

        process_updates(client, root);
        json_object_put(root);
    }

    VLOG("[TELEGRAM] Incoming receiver stopped.\n");
    fflush(stdout);
    return NULL;
}

static unsigned batch_total(const struct EventBatch *batch)
{
    return batch->knock + batch->strong_knock + batch->repeated_knock +
           batch->handle_rotation + batch->button;
}

static void format_clock(int64_t realtime_sec, char *out, size_t out_size)
{
    time_t seconds = (time_t)realtime_sec;
    struct tm local_time;
    if (!localtime_r(&seconds, &local_time) ||
        strftime(out, out_size, "%H:%M:%S", &local_time) == 0)
        snprintf(out, out_size, "--:--:--");
}

/* 예)
 * 16:42:03 ~ 16:42:08
 * 문고리 회전 의심 감지 3회
 * 문두드림 감지 2회
 * 버튼 눌림 5회
 */
static void format_batch_message(const struct EventBatch *batch,
                                 char *out, size_t out_size)
{
    char first[16];
    char last[16];
    size_t used = 0;
    unsigned knocks = batch->knock + batch->strong_knock;

#define APPEND(...)                                                        \
    do {                                                                   \
        if (used < out_size) {                                             \
            int n = snprintf(out + used, out_size - used, __VA_ARGS__);    \
            if (n > 0)                                                     \
                used += (size_t)n < out_size - used ? (size_t)n            \
                                                    : out_size - used - 1; \
        }                                                                  \
    } while (0)

    out[0] = '\0';
    format_clock(batch->first_sec, first, sizeof(first));
    format_clock(batch->last_sec, last, sizeof(last));
    if (strcmp(first, last) == 0)
        APPEND("%s", first);
    else
        APPEND("%s ~ %s", first, last);

    if (batch->handle_rotation)
        APPEND("\n문고리 회전 의심 감지 %u회", batch->handle_rotation);
    if (knocks) {
        APPEND("\n문두드림 감지 %u회", knocks);
        if (batch->strong_knock)
            APPEND(" (강한 충격 %u회)", batch->strong_knock);
    }
    if (batch->repeated_knock)
        APPEND("\n반복 두드림 패턴 감지 %u회", batch->repeated_knock);
    if (batch->button)
        APPEND("\n버튼 눌림 %u회", batch->button);

#undef APPEND
}

static int send_text(TelegramClient *client, const char *message)
{
    uint64_t now;
    int result;

    pthread_mutex_lock(&client->send_mutex);

    now = monotonic_now_ns();
    if (client->last_send_monotonic_ns != 0 && now != 0) {
        uint64_t earliest = client->last_send_monotonic_ns + TELEGRAM_MIN_SEND_GAP_NS;
        if (now < earliest)
            sleep_ns(earliest - now);
    }

    json_object *body = json_object_new_object();
    if (!body) {
        pthread_mutex_unlock(&client->send_mutex);
        return -1;
    }
    json_object_object_add(body, "chat_id",
                           json_object_new_string(client->chat_id));
    json_object_object_add(body, "text", json_object_new_string(message));
    const char *payload = json_object_to_json_string_ext(
        body, JSON_C_TO_STRING_PLAIN);

    json_object *response = NULL;
    result = api_request(client, "sendMessage", NULL, payload, 8000L, &response);
    if (response)
        json_object_put(response);
    json_object_put(body);

    if (result == 0)
        client->last_send_monotonic_ns = monotonic_now_ns();

    pthread_mutex_unlock(&client->send_mutex);
    return result;
}

/* 모인 이벤트가 있고 첫 이벤트 후 5초가 지났으면(force면 바로) 한 번에 전송 */
static void flush_batch(TelegramClient *client, int force)
{
    struct EventBatch batch;
    char message[512];
    unsigned total;
    int ready = 0;

    pthread_mutex_lock(&client->batch_mutex);
    total = batch_total(&client->batch);
    if (total > 0 &&
        (force || monotonic_now_ns() - client->batch.first_monotonic_ns >=
                      TELEGRAM_BATCH_WINDOW_NS)) {
        batch = client->batch;
        memset(&client->batch, 0, sizeof(client->batch));
        ready = 1;
    }
    pthread_mutex_unlock(&client->batch_mutex);

    if (!ready)
        return;

    format_batch_message(&batch, message, sizeof(message));
    if (send_text(client, message) == 0)
        VLOG("[TELEGRAM] Summary sent (%u events in 5s).\n", total);
    else
        fprintf(stderr, "[TELEGRAM] Summary send failed (%u events).\n", total);
    fflush(stdout);
}

static void *batch_thread_main(void *argument)
{
    TelegramClient *client = argument;

    while (!atomic_load(&client->stop_batch)) {
        sleep_ns(TELEGRAM_BATCH_POLL_NS);
        flush_batch(client, 0);
    }
    flush_batch(client, 1); /* 종료 직전 남은 이벤트도 전송 */
    return NULL;
}

int telegram_client_init(TelegramClient **out_client)
{
    TelegramClient *client;
    int token_result;
    int chat_result;
    int base_result;

    if (!out_client)
        return -1;
    *out_client = NULL;

    client = calloc(1, sizeof(*client));
    if (!client)
        return -1;

    atomic_init(&client->stop_receiver, false);
    atomic_init(&client->stop_batch, false);
    if (pthread_mutex_init(&client->send_mutex, NULL) != 0) {
        free(client);
        return -1;
    }
    if (pthread_mutex_init(&client->batch_mutex, NULL) != 0) {
        pthread_mutex_destroy(&client->send_mutex);
        free(client);
        return -1;
    }

    token_result = read_setting("TELEGRAM_TOKEN", client->token,
                                sizeof(client->token));
    chat_result = read_setting("TELEGRAM_CHAT_ID", client->chat_id,
                               sizeof(client->chat_id));
    base_result = read_setting("TELEGRAM_API_BASE", client->api_base,
                               sizeof(client->api_base));

    if (base_result <= 0 || client->api_base[0] == '\0')
        snprintf(client->api_base, sizeof(client->api_base),
                 "https://api.telegram.org");

    size_t base_length = strlen(client->api_base);
    while (base_length > 0 && client->api_base[base_length - 1] == '/')
        client->api_base[--base_length] = '\0';

    if (token_result <= 0 || chat_result <= 0 ||
        client->token[0] == '\0' || client->chat_id[0] == '\0') {
        fprintf(stderr,
                "[TELEGRAM] TELEGRAM_TOKEN / TELEGRAM_CHAT_ID missing in .env; Telegram disabled. Local TXT logging remains enabled.\n");
        client->enabled = 0;
        *out_client = client;
        return 0;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fprintf(stderr, "[TELEGRAM] curl_global_init failed\n");
        pthread_mutex_destroy(&client->batch_mutex);
        pthread_mutex_destroy(&client->send_mutex);
        free(client);
        return -1;
    }

    client->curl_initialized = 1;
    client->enabled = 1;

    int rc = pthread_create(&client->batch_thread, NULL, batch_thread_main, client);
    if (rc != 0) {
        fprintf(stderr, "[TELEGRAM] batch thread failed: %s; Telegram disabled.\n", strerror(rc));
        client->enabled = 0;
    } else {
        client->batch_started = 1;
    }
    VLOG("[TELEGRAM] .env loaded; outbound notifications enabled.\n");
    *out_client = client;
    return 0;
}

int telegram_client_start_receiver(TelegramClient *client)
{
    int rc;
    if (!client || !client->enabled)
        return 0;

    skip_old_updates(client);
    atomic_store(&client->stop_receiver, false);

    rc = pthread_create(&client->receiver_thread, NULL,
                        receiver_thread_main, client);
    if (rc != 0) {
        fprintf(stderr, "[TELEGRAM] pthread_create failed: %s\n", strerror(rc));
        return -1;
    }

    client->receiver_started = 1;
    return 0;
}

int telegram_client_notify_event(TelegramClient *client,
                                 const EventMessage *event)
{
    struct EventBatch *batch;
    unsigned *counter;

    if (!client || !client->enabled || !event)
        return 0;

    batch = &client->batch;
    switch (event->code) {
    case EVENT_KNOCK:           counter = &batch->knock; break;
    case EVENT_STRONG_KNOCK:    counter = &batch->strong_knock; break;
    case EVENT_REPEATED_KNOCK:  counter = &batch->repeated_knock; break;
    case EVENT_HANDLE_ROTATION: counter = &batch->handle_rotation; break;
    case EVENT_BUTTON_PRESS:    counter = &batch->button; break;
    default:
        return 0; /* Presence on/off and non-alert events are log-only. */
    }

    /* 바로 보내지 않고 횟수만 센다. 첫 이벤트 5초 뒤 batch 스레드가 한 번에 전송. */
    pthread_mutex_lock(&client->batch_mutex);
    if (batch_total(batch) == 0) {
        batch->first_sec = event->realtime_sec;
        batch->first_monotonic_ns = monotonic_now_ns();
    }
    batch->last_sec = event->realtime_sec;
    (*counter)++;
    pthread_mutex_unlock(&client->batch_mutex);
    return 0;
}

int telegram_client_send_text(TelegramClient *client, const char *text)
{
    if (!client || !client->enabled || !text || !text[0])
        return 0;
    return send_text(client, text);
}

/* sendPhoto (multipart). Same 1.1 s gap / send_mutex as text messages. */
int telegram_client_send_photo(TelegramClient *client, const char *photo_path,
                               const char *caption)
{
    char url[TELEGRAM_API_BASE_MAX + TELEGRAM_TOKEN_MAX + 64];
    struct ResponseBuffer response = {0};
    curl_mime *mime = NULL;
    curl_mimepart *part;
    CURL *curl;
    CURLcode rc;
    long http_status = 0;
    int result = -1;

    if (!client || !client->enabled || !photo_path || !photo_path[0])
        return 0;
    if (build_api_url(client, "sendPhoto", NULL, url, sizeof(url)) < 0)
        return -1;

    pthread_mutex_lock(&client->send_mutex);
    uint64_t now = monotonic_now_ns();
    if (client->last_send_monotonic_ns != 0 && now != 0) {
        uint64_t earliest = client->last_send_monotonic_ns + TELEGRAM_MIN_SEND_GAP_NS;
        if (now < earliest)
            sleep_ns(earliest - now);
    }

    curl = curl_easy_init();
    if (curl) {
        mime = curl_mime_init(curl);
        part = curl_mime_addpart(mime);
        curl_mime_name(part, "chat_id");
        curl_mime_data(part, client->chat_id, CURL_ZERO_TERMINATED);
        if (caption && caption[0]) {
            part = curl_mime_addpart(mime);
            curl_mime_name(part, "caption");
            curl_mime_data(part, caption, CURL_ZERO_TERMINATED); /* Telegram limit 1024 chars */
        }
        part = curl_mime_addpart(mime);
        curl_mime_name(part, "photo");
        if (curl_mime_filedata(part, photo_path) == CURLE_OK) {
            curl_easy_setopt(curl, CURLOPT_URL, url);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, TELEGRAM_CONNECT_TIMEOUT_MS);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
            curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, response_write_callback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
            rc = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
            json_object *root = (rc == CURLE_OK && response.data) ? json_tokener_parse(response.data) : NULL;
            json_object *ok_value = NULL;
            if (http_status == 200 && root && json_object_object_get_ex(root, "ok", &ok_value) &&
                json_object_get_boolean(ok_value))
                result = 0;
            if (root)
                json_object_put(root);
            if (result != 0)
                fprintf(stderr, "[TELEGRAM] sendPhoto failed (%s, HTTP %ld)\n",
                        curl_easy_strerror(rc), http_status);
        } else {
            fprintf(stderr, "[TELEGRAM] Cannot read photo %s\n", photo_path);
        }
        curl_mime_free(mime);
        curl_easy_cleanup(curl);
    }
    if (result == 0)
        client->last_send_monotonic_ns = monotonic_now_ns();
    pthread_mutex_unlock(&client->send_mutex);
    free(response.data);
    return result;
}

void telegram_client_shutdown(TelegramClient *client)
{
    if (!client)
        return;

    atomic_store(&client->stop_receiver, true);
    atomic_store(&client->stop_batch, true);
    if (client->receiver_started)
        pthread_join(client->receiver_thread, NULL);
    if (client->batch_started)
        pthread_join(client->batch_thread, NULL); /* 남은 요약 전송 후 종료 */

    if (client->curl_initialized)
        curl_global_cleanup();

    pthread_mutex_destroy(&client->batch_mutex);
    pthread_mutex_destroy(&client->send_mutex);
    memset(client->token, 0, sizeof(client->token));
    free(client);
}
