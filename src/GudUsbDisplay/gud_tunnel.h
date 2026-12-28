/* SPDX-License-Identifier: MIT */
/* GUD tunnel, version 1: wire format. See docs/PROTOCOL.md. Valid C and C++. */
#ifndef GUD_TUNNEL_H
#define GUD_TUNNEL_H
#include <stdint.h>

#define GUD_TUNNEL_MAGIC 0x54445547u /* "GUDT" on the wire */
#define GUD_TUNNEL_VERSION 1

#define GUD_TUNNEL_HDR_SIZE 20u
#define GUD_TUNNEL_PAD_ALIGN 512u
#define GUD_TUNNEL_PAD_SIZE 4u
#define GUD_TUNNEL_READ_SIZE 16384u /* the app always reads with this size */
#define GUD_TUNNEL_MAX_CTRL 4096u
#define GUD_TUNNEL_MAX_BULK (64u << 20)

enum gud_tunnel_type {
	GUD_TUNNEL_HELLO = 1,     /* PC -> app */
	GUD_TUNNEL_HELLO_ACK = 2, /* app -> PC */
	GUD_TUNNEL_CTRL_IN = 3,   /* PC -> app */
	GUD_TUNNEL_CTRL_OUT = 4,  /* PC -> app */
	GUD_TUNNEL_CTRL_RESP = 5, /* app -> PC */
	GUD_TUNNEL_BULK = 6,      /* PC -> app */
	GUD_TUNNEL_BYE = 7,       /* both */
	GUD_TUNNEL_EVENT = 8      /* app -> PC */
};

#define GUD_TUNNEL_EVENT_ORIENTATION 1

#pragma pack(push, 1)
/* All fields little-endian. */
struct gud_tunnel_hdr {
	uint32_t magic;
	uint8_t type;
	uint8_t request; /* GUD_REQ_*, otherwise 0 */
	uint8_t status;  /* GUD_STATUS_*, only in CTRL_RESP, otherwise 0 */
	uint8_t reserved;
	uint16_t seq;
	uint16_t value;
	uint32_t length;  /* payload without header and padding */
	uint32_t hdr_crc; /* CRC-32/ISO-HDLC over the 16 bytes before */
};
#pragma pack(pop)

#endif
