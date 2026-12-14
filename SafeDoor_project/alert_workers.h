#ifndef SAFEDOOR_ALERT_WORKERS_H
#define SAFEDOOR_ALERT_WORKERS_H

#include "telegram.h"

/*
 * P4 worker threads for camera (Python) alerts.
 *
 *   Thread A (알림/증거): sends alert text + evidence photo to the phone (Telegram).
 *                         Bluetooth delivery can be added here later.
 *   Thread B (음성):      speaks warning sentences on the speaker (TTS), one at a time.
 *
 * The P4 main thread only puts jobs into the two queues. Each queue has its own
 * mutex + condition variable; a worker holds its queue mutex only while taking
 * a job, never while sending or speaking, so no thread ever holds two locks
 * (Telegram's send_mutex is taken inside telegram_client_send_*, after the
 * queue mutex is released). The speaker is used by thread B only, so it needs
 * no lock of its own.
 */

typedef struct AlertWorkers AlertWorkers;

int alert_workers_start(AlertWorkers **out, TelegramClient *telegram);

/* kind: "alert" or "notice". photo/speech may be empty. Never blocks. */
void alert_workers_submit(AlertWorkers *workers, const char *kind,
                          const char *text, const char *photo, const char *speech);

/* Wakes both threads, waits for them to finish their current job (pending jobs are dropped), frees. */
void alert_workers_stop(AlertWorkers *workers);

#endif
