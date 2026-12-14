#ifndef SAFEDOOR_TELEGRAM_H
#define SAFEDOOR_TELEGRAM_H

#include "event.h"

typedef struct TelegramClient TelegramClient;

/* Reads TELEGRAM_TOKEN / TELEGRAM_CHAT_ID from environment or .env.
 * Missing credentials disable Telegram but do not stop local logging.
 */
int telegram_client_init(TelegramClient **out_client);

/* Starts a background long-poll receiver. Incoming authorized text is printed. */
int telegram_client_start_receiver(TelegramClient *client);

/* Counts knock, strong knock, repeated knock, rotation, button events and
 * sends one summary message 5 seconds after the first event (e.g. "문두드림 감지 2회"). */
int telegram_client_notify_event(TelegramClient *client,
                                 const EventMessage *event);

/* Sends one text / one photo with caption (thread-safe; serialized by send_mutex).
 * Return 0 also when Telegram is disabled. */
int telegram_client_send_text(TelegramClient *client, const char *text);
int telegram_client_send_photo(TelegramClient *client, const char *photo_path,
                               const char *caption);

/* Stops receiver thread and releases libcurl resources. */
void telegram_client_shutdown(TelegramClient *client);

#endif
