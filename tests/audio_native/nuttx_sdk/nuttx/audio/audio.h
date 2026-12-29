/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_NUTTX_AUDIO_H
#define TEST_AUDIO_NUTTX_AUDIO_H

#include <stdint.h>
#include <nuttx/queue.h>

#define AUDIO_MSG_DEQUEUE 1
#define AUDIO_MSG_USER 100

#define AUDIO_TYPE_INPUT 1
#define AUDIO_TYPE_OUTPUT 2

#define AUDIOIOC_GETBUFFERINFO 1u
#define AUDIOIOC_ALLOCBUFFER 2u
#define AUDIOIOC_ENQUEUEBUFFER 3u
#define AUDIOIOC_START 4u
#define AUDIOIOC_STOP 5u
#define AUDIOIOC_FREEBUFFER 6u
#define AUDIOIOC_UNREGISTERMQ 7u
#define AUDIOIOC_RELEASE 8u
#define AUDIOIOC_RESERVE 9u
#define AUDIOIOC_CONFIGURE 10u
#define AUDIOIOC_REGISTERMQ 11u

struct ap_buffer_s {
	struct dq_entry_s dq_entry;
	uint8_t *samp;
	uint32_t nbytes;
	uint32_t curbyte;
	uint16_t flags;
};

struct audio_buf_desc_s {
	int numbytes;
	union {
		struct ap_buffer_s **pbuffer;
		struct ap_buffer_s *buffer;
	} u;
};

struct ap_buffer_info_s {
	uint32_t buffer_size;
	uint32_t nbuffers;
};

struct audio_msg_s {
	uint16_t msg_id;
	union {
		void *ptr;
	} u;
};

struct audio_caps_s {
	uint8_t ac_len;
	uint8_t ac_type;
	uint8_t ac_channels;
	union {
		uint16_t hw[2];
		uint8_t b[4];
	} ac_controls;
};

struct audio_caps_desc_s {
	struct audio_caps_s caps;
};

#endif /* TEST_AUDIO_NUTTX_AUDIO_H */
