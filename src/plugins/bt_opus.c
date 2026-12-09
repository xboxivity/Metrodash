// The Opus encoder the DualSense takes over Bluetooth, as the plugin uses it: only the CELT part of libopus 1.5.2 (fixed point), for
// frames of 10 ms of 48 kHz at a fixed size. The Opus packet's first byte (TOC) is written here: CELT only, full band, 10 ms, one
// frame; 0xF4 for stereo, 0xF0 for mono.
#include <stdint.h>

#include "arch.h"
#include "celt.h"
#include "modes.h"

#include "bt_opus.h"

// Room for the encoder's state, which libopus sizes at run time.
static uint64_t state[0x8000 / 8];
static CELTEncoder *encoder;

int bt_opus_init(void)
{
	encoder = 0;
	const int size = celt_encoder_get_size(2);
	if (size <= 0 || (unsigned)size > sizeof state)
		return -size - 1;
	CELTEncoder *const e = (CELTEncoder *)(void *)state;
	if (celt_encoder_init(e, 48000, 2, 0) != OPUS_OK)
		return -1;
	// No header bytes of CELT's own, a constant size, and the least work.
	(void)celt_encoder_ctl(e, CELT_SET_SIGNALLING(0));
	(void)celt_encoder_ctl(e, OPUS_SET_VBR(0));
	(void)celt_encoder_ctl(e, OPUS_SET_COMPLEXITY(0));
	encoder = e;
	return size;
}

int bt_opus_encode(const int16_t *stereo, uint8_t *packet, int bytes, int channels)
{
	if (!encoder || bytes < 2 || bytes > BT_OPUS_BYTES)
		return -1;
	const int coded = channels == 1 ? 1 : 2;
	(void)celt_encoder_ctl(encoder, CELT_SET_CHANNELS(coded));
	packet[0] = coded == 1 ? 0xF0 : 0xF4;
	const int n = celt_encode_with_ec(encoder, stereo, BT_OPUS_FRAMES, packet + 1, bytes - 1, 0);
	return n == bytes - 1 ? 0 : -1;
}
