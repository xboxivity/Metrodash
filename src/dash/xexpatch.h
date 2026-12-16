// Sets the title ID of an XEX2 made by xsdk's elf2xex.py, and redoes the header digest, as the packer would have
// with --title-id. The header digest is the SHA-1 of the header from the security info's 0x17C on, then of the header
// up to the security info's 8th byte; the title ID is the fourth dword of the execution info block.

#ifndef XEXPATCH_H
#define XEXPATCH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint32_t xp_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void xp_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

typedef struct {
	uint32_t h[5];
	uint64_t bytes;
	uint8_t block[64];
	uint32_t used;
} XpSha1;

static uint32_t xp_rol(uint32_t v, unsigned n)
{
	return v << n | v >> (32 - n);
}

static void xp_sha1_block(XpSha1 *s, const uint8_t *p)
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = xp_be32(p + i * 4);
	for (int i = 16; i < 80; i++)
		w[i] = xp_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		const uint32_t t = xp_rol(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = xp_rol(b, 30);
		b = a;
		a = t;
	}
	s->h[0] += a;
	s->h[1] += b;
	s->h[2] += c;
	s->h[3] += d;
	s->h[4] += e;
}

static void xp_sha1_init(XpSha1 *s)
{
	s->h[0] = 0x67452301;
	s->h[1] = 0xEFCDAB89;
	s->h[2] = 0x98BADCFE;
	s->h[3] = 0x10325476;
	s->h[4] = 0xC3D2E1F0;
	s->bytes = 0;
	s->used = 0;
}

static void xp_sha1_update(XpSha1 *s, const uint8_t *data, size_t n)
{
	s->bytes += n;
	while (n) {
		const size_t take = 64 - s->used < n ? 64 - s->used : n;
		memcpy(s->block + s->used, data, take);
		s->used += (uint32_t)take;
		data += take;
		n -= take;
		if (s->used == 64) {
			xp_sha1_block(s, s->block);
			s->used = 0;
		}
	}
}

static void xp_sha1_final(XpSha1 *s, uint8_t out[20])
{
	const uint64_t bits = s->bytes * 8;
	const uint8_t one = 0x80;
	const uint8_t zero = 0;
	xp_sha1_update(s, &one, 1);
	while (s->used != 56)
		xp_sha1_update(s, &zero, 1);
	uint8_t length[8];
	for (int i = 0; i < 8; i++)
		length[i] = (uint8_t)(bits >> (56 - 8 * i));
	xp_sha1_update(s, length, 8);
	for (int i = 0; i < 5; i++)
		xp_put32(out + i * 4, s->h[i]);
}

enum { XP_EXECUTION_INFO = 0x00040006 };

// With media_id, version and base_version too when version is not 0 (a test: whether XAM matches a title update to them).
static int xex_set_identity(uint8_t *xex, size_t size, uint32_t title_id, uint32_t media_id, uint32_t version, uint32_t base_version);

// Returns 0 on success, -1 if xex isn't an XEX2 this can patch.
__attribute__((unused)) static int xex_set_title_id(uint8_t *xex, size_t size, uint32_t title_id)
{
	return xex_set_identity(xex, size, title_id, 0, 0, 0);
}

static int xex_set_identity(uint8_t *xex, size_t size, uint32_t title_id, uint32_t media_id, uint32_t version, uint32_t base_version)
{
	if (size < 0x100 || memcmp(xex, "XEX2", 4) != 0)
		return -1;
	const uint32_t header_size = xp_be32(xex + 8);
	const uint32_t security = xp_be32(xex + 0x10);
	const uint32_t count = xp_be32(xex + 0x14);
	if (header_size > size || security + 0x17C > header_size || count > 64)
		return -1;
	uint32_t block = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (xp_be32(xex + 0x18 + i * 8) == XP_EXECUTION_INFO)
			block = xp_be32(xex + 0x18 + i * 8 + 4);
	}
	if (!block || block + 16 > header_size)
		return -1;
	xp_put32(xex + block + 12, title_id);
	if (version) {
		xp_put32(xex + block, media_id);
		xp_put32(xex + block + 4, version);
		xp_put32(xex + block + 8, base_version);
	}
	XpSha1 sha;
	uint8_t digest[20];
	xp_sha1_init(&sha);
	xp_sha1_update(&sha, xex + security + 0x17C, header_size - (security + 0x17C));
	xp_sha1_update(&sha, xex, security + 8);
	xp_sha1_final(&sha, digest);
	memcpy(xex + security + 0x164, digest, 20);
	return 0;
}

#endif
