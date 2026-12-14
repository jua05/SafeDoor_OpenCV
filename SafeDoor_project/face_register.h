#ifndef SAFEDOOR_FACE_REGISTER_H
#define SAFEDOOR_FACE_REGISTER_H

#include <stddef.h>

/*
 * Face registration from Telegram (runs inside P4).
 *
 * Shared resource: registered faces (registration_photos/, face_db/).
 *   - Inside P4: face_mutex (pthread) serializes photo saves and registration.
 *   - Between P4 and the Python camera process: flock on face_db/.lock
 *     (exclusive while registering, shared while Python reloads).
 * Lock order: face_mutex -> face_db flock. Never hold either one during
 * network I/O (downloads happen before, replies are sent after).
 */

/* English letters, digits, _ and -, 1..32 chars (same rule as register_faces.py). */
int face_name_valid(const char *name);

/* Path of a temporary file to download into (same filesystem as the photos). */
int face_download_temp_path(char *out, size_t out_size);

/* Moves a downloaded photo into registration_photos/<name>/.
 * On success returns 0 and sets *photo_count to the number of photos stored. */
int face_store_photo(const char *name, const char *temp_path, int *photo_count);

/* Runs register_faces.py for <name>. Writes a short Korean result to summary.
 * Returns 0 when the registration was saved. */
int face_register_run(const char *name, int overwrite, char *summary, size_t summary_size);

/* Lists registered names and pending photo counts. */
void face_list(char *out, size_t out_size);

/* Tells the Python camera program to reload face_db (UDP). */
void face_notify_reload(void);

#endif
