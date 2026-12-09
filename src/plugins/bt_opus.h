#pragma once
#include <stdint.h>

// 10 ms at 48 kHz, in, and the largest packet made of it.
enum { BT_OPUS_FRAMES = 480, BT_OPUS_BYTES = 200 };

// Returns the size of the encoder's state, or less than 0.
int bt_opus_init(void);
// BT_OPUS_FRAMES pairs of samples into a packet of exactly that many bytes (BT_OPUS_BYTES at most), coded as one channel (the two
// brought together) or two; 0 when it worked.
int bt_opus_encode(const int16_t *stereo, uint8_t *packet, int bytes, int channels);
