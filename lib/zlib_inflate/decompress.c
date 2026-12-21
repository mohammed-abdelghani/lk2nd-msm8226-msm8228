/* Copyright (c) 2015, The Linux Foundation. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *   * Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above
 *     copyright notice, this list of conditions and the following
 *     disclaimer in the documentation and/or other materials provided
 *     with the distribution.
 *   * Neither the name of The Linux Foundation, Inc. nor the names of its
 *     contributors may be used to endorse or promote products derived
 *     from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
 * OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#define NO_GZIP

#include "zutil.h"

#ifdef DYNAMIC_CRC_TABLE
#include "crc32.h"
#endif

#include "zconf.h"
#include "zlib.h"
#include "inftrees.h"
#include "inflate.h"
#include "inffast.h"
#include "decompress.h"
#include <sys/types.h>	/* for size_t */
#include <stdint.h>
#include <string.h>
#include <debug.h>
#include <malloc.h>

#define GZIP_HEADER_LEN 10
#define GZIP_FILENAME_LIMIT 256

/*
 * LZ4 legacy format, as produced by "lz4 -l" and used by the kernel's
 * CONFIG_KERNEL_LZ4: a 0x184C2102 magic followed by chunks, each
 * prefixed with a 4-byte little-endian compressed size.
 */
#define LZ4_LEGACY_MAGIC	0x184C2102

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * Decode a single LZ4 block. Returns 0 on success and stores the
 * decompressed size in out_len, or -1 on malformed input.
 */
static int lz4_block_decode(const uint8_t *in, size_t in_len,
			    uint8_t *out, size_t out_cap, size_t *out_len)
{
	const uint8_t *ip = in;
	const uint8_t *in_end = in + in_len;
	uint8_t *op = out;
	uint8_t *out_end = out + out_cap;

	while (ip < in_end) {
		unsigned int token = *ip++;
		size_t lit_len = token >> 4;

		if (lit_len == 15) {
			unsigned int s;

			do {
				if (ip >= in_end)
					return -1;
				s = *ip++;
				lit_len += s;
			} while (s == 255);
		}

		if ((size_t)(in_end - ip) < lit_len ||
		    (size_t)(out_end - op) < lit_len)
			return -1;
		memcpy(op, ip, lit_len);
		op += lit_len;
		ip += lit_len;

		if (ip >= in_end)
			break; /* last sequence carries literals only */

		if (in_end - ip < 2)
			return -1;

		unsigned int offset = ip[0] | (ip[1] << 8);
		ip += 2;
		if (offset == 0 || offset > (size_t)(op - out))
			return -1;

		size_t match_len = (token & 0xF) + 4;
		if ((token & 0xF) == 15) {
			unsigned int s;

			do {
				if (ip >= in_end)
					return -1;
				s = *ip++;
				match_len += s;
			} while (s == 255);
		}

		if ((size_t)(out_end - op) < match_len)
			return -1;

		{
			const uint8_t *m = op - offset;
			size_t k;

			for (k = 0; k < match_len; k++)
				op[k] = m[k];
		}
		op += match_len;
	}

	*out_len = op - out;
	return 0;
}

/*
 * Decompress an LZ4 legacy stream (CONFIG_KERNEL_LZ4 format).
 * Returns 0 on success and stores the decompressed size in out_len.
 */
static int unlz4_decompress(const uint8_t *src, size_t src_len,
			    uint8_t *dst, size_t dst_cap, size_t *out_len)
{
	uint8_t *outp = dst;
	size_t pos = 0;

	if (src_len < 4 || rd_le32(src) != LZ4_LEGACY_MAGIC)
		return -1;
	pos += 4;
	src_len -= 4;

	for (;;) {
		uint32_t csize;
		size_t dlen;

		if (src_len < 4)
			break; /* trailing bytes mark the end of the stream */

		csize = rd_le32(src + pos);
		pos += 4;
		src_len -= 4;

		if (csize == LZ4_LEGACY_MAGIC)
			continue;
		if (csize == 0)
			break;
		if (csize > src_len)
			return -1;

		if (lz4_block_decode(src + pos, csize, outp,
				     dst_cap - (size_t)(outp - dst), &dlen) < 0)
			return -1;
		outp += dlen;
		pos += csize;
		src_len -= csize;
	}

	*out_len = outp - dst;
	return 0;
}

/*
 * check if the input "buf" file is an LZ4 legacy package
 * (CONFIG_KERNEL_LZ4 kernel image).
 */
int is_lz4_package(unsigned char *buf, unsigned int len)
{
	return len >= 4 && buf && rd_le32(buf) == LZ4_LEGACY_MAGIC;
}

static void zlib_free(voidpf qpaque, void *addr)
{
	return free(addr);
}

static void *zlib_alloc(voidpf qpaque, uInt items, size_t size)
{
	return malloc(items * size);
}

/* decompress gzip file "in_buf", return 0 if decompressed successful,
 * return -1 if decompressed failed.
 * in_buf - input gzip file
 * in_len - input the length file
 * out_buf - output the decompressed data
 * out_buf_len - the available length of out_buf
 * pos - position of the end of gzip file
 * out_len - the length of decompressed data
 */
int decompress(unsigned char *in_buf, unsigned int in_len,
		       unsigned char *out_buf,
		       unsigned int out_buf_len,
		       unsigned int *pos,
		       unsigned int *out_len) {
	struct z_stream_s *stream;
	int rc = -1;
	int i;

	if (is_lz4_package(in_buf, in_len)) {
		size_t dlen;

		if (unlz4_decompress(in_buf, in_len, out_buf,
				     out_buf_len, &dlen)) {
			dprintf(INFO, "lz4 decompression failed.\n");
			return -1;
		}
		if (pos)
			*pos = in_len;
		if (out_len)
			*out_len = dlen;
		return 0;
	}

	if (in_len < GZIP_HEADER_LEN) {
		dprintf(INFO, "the input data is not a gzip package.\n");
		return rc;
	}
	if (out_buf_len < in_len) {
		dprintf(INFO, "the avaiable length of out_buf is not enough.\n");
		return rc;
	}

	stream = malloc(sizeof(*stream));
	if (stream == NULL) {
		dprintf(INFO, "allocating z_stream failed.\n");
		return rc;
	}

	stream->zalloc = zlib_alloc;
	stream->zfree = zlib_free;
	stream->next_out = out_buf;
	stream->avail_out = out_buf_len;

	/* skip over gzip header */
	stream->next_in = in_buf + GZIP_HEADER_LEN;
	stream->avail_in = in_len - GZIP_HEADER_LEN;
	/* skip over asciz filename */
	if (in_buf[3] & 0x8) {
		int found = 0;

		for (i = 0; i < GZIP_FILENAME_LIMIT && stream->avail_in; i++) {
			if (*stream->next_in++ == '\0') {
				found = 1;
				break;
			}
			stream->avail_in--;
		}
		if (!found) {
			dprintf(INFO, "header error\n");
			goto gunzip_end;
		}
		stream->avail_in--;
	}

	rc = inflateInit2(stream, -MAX_WBITS);
	if (rc != Z_OK) {
		dprintf(INFO, "inflateInit2 failed!\n");
		goto gunzip_end;
	}

	rc = inflate(stream, 0);
	/* Z_STREAM_END is "we unpacked it all" */
	if (rc == Z_STREAM_END) {
		rc = 0;
	} else if (rc != Z_OK) {
		dprintf(INFO, "uncompression error \n");
		rc = -1;
	}

	inflateEnd(stream);
	if (pos)
		/* alculation the length of the compressed package */
		*pos = stream->next_in - in_buf + 8;

	if (out_len)
		*out_len = stream->total_out;

gunzip_end:
	free(stream);
	return rc; /* returns 0 if decompressed successful */
}

/* check if the input "buf" file was a gzip package.
 * Return true if the input "buf" is a gzip package.
 */
int is_gzip_package(unsigned char *buf, unsigned int len)
{
	if (len < 10 || !buf || buf[0] != 0x1f ||
		buf[1] != 0x8b || buf[2] != 0x08)
	{
		return false;
	}

	return true;
}
