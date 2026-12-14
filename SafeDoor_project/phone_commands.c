#define _POSIX_C_SOURCE 200809L
#include "phone_commands.h"
#include "config.h"

#include <arpa/inet.h>
#include <errno.h>
#include <json-c/json.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int send_local_udp(int port, const char *json)
{
    struct sockaddr_in dst;
    int rc = 0;
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return -1;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    if (sendto(sock, json, strlen(json), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        fprintf(stderr, "[PHONE] UDP %d send failed: %s\n", port, strerror(errno));
        rc = -1;
    }
    close(sock);
    return rc;
}

int phone_say(const char *sentence)
{
    int rc;
    json_object *root = json_object_new_object();
    if (!root)
        return -1;
    /* json-c escapes quotes/newlines in the typed text */
    json_object_object_add(root, "kind", json_object_new_string("say"));
    json_object_object_add(root, "text", json_object_new_string(""));
    json_object_object_add(root, "photo", json_object_new_string(""));
    json_object_object_add(root, "speech", json_object_new_string(sentence));
    rc = send_local_udp(VISION_ALERT_UDP_PORT,
                        json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN));
    json_object_put(root);
    printf("[PHONE] Speak: \"%s\"\n", sentence);
    fflush(stdout);
    return rc;
}

int phone_live(int on)
{
    printf("[PHONE] Live view %s requested\n", on ? "start" : "stop");
    fflush(stdout);
    return send_local_udp(VISION_UDP_PORT, on ? "{\"type\":\"live\",\"value\":1}"
                                              : "{\"type\":\"live\",\"value\":0}");
}
