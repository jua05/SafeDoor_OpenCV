#ifndef SAFEDOOR_PHONE_COMMANDS_H
#define SAFEDOOR_PHONE_COMMANDS_H

/*
 * Commands typed on the phone (Telegram), handed to the parts that already exist:
 *
 *   /say 문장   -> UDP 127.0.0.1:VISION_ALERT_UDP_PORT {"kind":"say","speech":"문장"}
 *                  P4 main thread -> thread B (스피커) speaks it with TTS_PROGRAM.
 *   /live       -> UDP 127.0.0.1:VISION_UDP_PORT {"type":"live","value":1}
 *   /live off      {"type":"live","value":0}
 *                  The camera process (safedoor_camera.py, live_stream.py) opens the
 *                  camera and replies on Telegram with the live-view link.
 *
 * Both are fire-and-forget UDP sends; no lock is held and nothing blocks.
 */

int phone_say(const char *sentence);
int phone_live(int on);

#endif
