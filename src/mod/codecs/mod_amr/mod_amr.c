/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2014, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either express or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Anthony Minessale II <anthm@freeswitch.org>
 * Brian K. West <brian@freeswitch.org>
 * Dragos Oancea <dragos.oancea@athonet.com>
 * Federico Favaro <federico.favaro@athonet.com>
 * Marco Sinibaldi <marco.sinibaldi@athonet.com>
 *
 * The amr codec itself is not distributed with this module.
 *
 * mod_amr.c -- GSM-AMR (AMR-NB) Codec Module
 *
 *
 * RTP payload format: RFC 4867. Frame types and sizes: 3GPP TS 26.101 Table 1a.
 *
 *		Mode   Bit rate      Speech bits      Mode   Bit rate      Speech bits
 *		0       4.75 kbit/s   95              4       7.40 kbit/s  148
 *		1       5.15 kbit/s  103              5       7.95 kbit/s  159
 *		2       5.90 kbit/s  118              6      10.2  kbit/s  204
 *		3       6.70 kbit/s  134              7      12.2  kbit/s  244
 *		FT 8: SID (39 bits); FT 9-14: not AMR (other codecs' SIDs, reserved); FT 15: NO_DATA
 *
 * Two implementations are registered, octet aligned and bandwidth efficient, and both are offered
 * (on dynamic payload types the core assigns), each with octet-align stated. Offers with crc or
 * robust-sorting other than 0, with interleaving (which means interleaving, RFC 4867 8.1), or with
 * a mode-set without a mode 0-7, are not matched; other entries of a mode-set are dropped. Answers
 * always state octet-align, return crc and robust-sorting as offered (0), and leave out other
 * offered parameters. A codec runs on the implementation of the format it uses, so the core
 * transcodes between legs whose formats differ. Legs on the same implementation pass payloads as they
 * are, unless the other leg's mode-set lacks a mode we answered, or it takes no SID frames and this one
 * may send them: then they are transcoded. Built without opencore-amrnb (AMR_PASSTHROUGH),
 * the module only relays payloads: one payload type is offered and amr.conf is not read.
 *
 * A payload may carry up to 12 frames (240 ms, the maxptime TS 26.114 offers; RFC 4867 sets no
 * limit, more are concealed); they are decoded one after the other,
 * except frames at RTP timestamps the previous payload already covered (the last frame of a
 * payload always is): a sender cannot make the codec produce more audio than time passes.
 * A payload that is not valid in the negotiated format but is in the other one is decoded as
 * such: the far end may still send the old format right after a re-INVITE changed it. Some are
 * valid in both. The other format is taken only when it reads as an ordinary payload (no Q=0
 * frame, no RTP padding, octet aligned: no reserved or padding bit set) and the negotiated one
 * does not; other payloads in the negotiated format, if valid, else concealed.
 * Encoding sends one frame (20 ms) per payload, from the first 20 ms of its input (less is
 * padded with silence), and never a mode request (CMR 15). The encoder makes no SID frames
 * (no DTX); received SID frames are decoded to comfort noise.
 *
 * A received mode request (CMR 0-7) replaces the previous one and caps the encoding mode at the
 * highest mode of the mode-set not above it (the lowest one if none is), honouring
 * mode-change-neighbor and mode-change-period; CMR 15 ends a request. CMR 8-14, and a mode outside
 * the mode-set of the received fmtp, are ignored (RFC 4867 4.3.1); with mode-set-overwrite a mode of
 * that mode-set we do not encode is followed (TS 26.114 7.5.2.1.2.2). The session read codec, or the media bug copy of it, passes them to
 * the session write codec; a request stays across a codec reset (switch_core_codec_reset), as does
 * the encoder's mode stepping. Undecodable payloads (also: more than 3 bytes after the frames,
 * unless RTP padding) are concealed as lost frames, their CMR ignored, with a WARNING at the 1st,
 * 251st, ... of them. A packet the jitter buffer lost (SFF_PLC; it reaches the codec only with a jitter
 * buffer, rtp_jitter_buffer_plc=false and no cng_plc, else the core conceals) is decoded as a lost
 * frame, whatever payload comes with it: the decoder conceals and fades out.
 *
 * XML Parameters (on/off values: anything switch_true() accepts: true, on, yes, non-zero ...)
 *
 * default-bitrate
 *		Mode 0-7, default 7. Without a configured mode-set: offered, and answered to an offer
 *		without mode-set (with mode-set-overwrite, to every offer). With mode-set-overwrite and
 *		mode-set-overwrite-with-default-bitrate: offered and answered to every offer.
 *		Encoding starts at the highest mode it may use, not at default-bitrate; adjust-bitrate
 *		"default" moves it to the highest mode it may use not above default-bitrate (else the
 *		lowest one above).
 * volte
 *		Default off. Adds "max-red=0; mode-change-capability=2" to offers and answers
 *		(3GPP TS 26.114).
 * adjust-bitrate
 *		Default off. Vary bitrate according to feedback from RTCP, within the negotiated
 *		mode-set. Only with RTCP enabled.
 * force-oa
 *		Default off. Octet aligned when an offer does not state octet-align (RFC 4867: bandwidth
 *		efficient): for peers that leave it out but mean octet aligned; interop only. The core
 *		then matches the octet-aligned implementation, and our answer states octet-align=1. A
 *		stated octet-align is followed. An answer that leaves it out gets the one we offered on
 *		its payload type (the core fills it in). Our offers are not changed.
 * force-be
 *		Default off. Bandwidth efficient when the fmtp does not state octet-align. That is
 *		already the RFC 4867 default: its only effect is to cancel force-oa.
 * mode-set-overwrite
 *		Default off. Answer our mode-set instead of the offered one (deviates from RFC 4867
 *		8.3.1). Which one: see mode-set-overwrite-with-default-bitrate; with it (the default)
 *		offers carry default-bitrate as well.
 *		Encode within the offered and answered sets, else within the offered one.
 * mode-set-overwrite-with-default-bitrate
 *		Default on: mode-set-overwrite offers and answers default-bitrate.
 *		Off: it offers and answers mode-set (default-bitrate if none is configured).
 * invite-prefer-oa
 *		Default off. Of an offer with several AMR payload types, skip the bandwidth-efficient
 *		ones, with or without an fmtp (one without octet-align is octet aligned with force-oa),
 *		if it has an octet-aligned one we can match.
 * invite-prefer-be
 *		Default off. Of an offer with several AMR payload types, skip the octet-aligned ones,
 *		if it has a bandwidth-efficient one we can match.
 * mode-set
 *		Default none. Modes 0-7 (others are dropped with a WARNING). Offered, and answered to an
 *		offer without mode-set; with mode-set-overwrite answered to every offer. Not used when
 *		mode-set-overwrite and mode-set-overwrite-with-default-bitrate are both on
 *		(default-bitrate instead).
 * debug
 *		Default off. Log FT, Q and frame flag of the first frame and the size of every payload
 *		(in the format it is decoded in) at DEBUG, undecodable ones as such. Also: API
 *		"amr_debug on|off". "amr_show" prints the configuration.
 * silence-supp-off
 *		Default off. Sessions that set up an AMR codec get suppress_cng: no CN, and
 *		'a=silenceSupp:off - - - -' in the SDP.
 * fmtp-extra
 *		Default none. Appended to the fmtp of offers and answers.
 *
 */

#include "switch.h"

SWITCH_MODULE_LOAD_FUNCTION(mod_amr_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_amr_unload);
SWITCH_MODULE_DEFINITION(mod_amr, mod_amr_load, mod_amr_unload, NULL);

static switch_mutex_t *global_lock;
static volatile switch_atomic_t global_debug;
static char AMR_CONFIGURATION[2000];

#define SWITCH_AMR_MAX_FMTP_PARAMS 32
#define SWITCH_AMR_FMTP_SIZE 1024
#define SWITCH_AMR_MODES 9 /* speech modes 0-7 and the Silence Descriptor (SID) */

static struct {
	switch_byte_t default_bitrate;
	switch_byte_t volte;
	switch_byte_t adjust_bitrate;
	switch_byte_t force_oa;
	switch_byte_t force_be;
	switch_byte_t mode_set_overwrite;
	switch_byte_t mode_set_overwrite_with_default_bitrate;
	switch_byte_t invite_prefer_oa;
	switch_byte_t invite_prefer_be;
	/* the configured mode-set */
	uint16_t enc_modes;
	char *fmtp_extra;
	switch_byte_t silence_supp_off;
} globals;

/* fmtp key: drop spaces before "=" */
static void amr_trim_key(char *key)
{
	size_t len = strlen(key);

	while (len && key[len - 1] == ' ') key[--len] = '\0';
}

#ifndef AMR_PASSTHROUGH
#include "opencore-amrnb/interf_enc.h"
#include "opencore-amrnb/interf_dec.h"

typedef enum {
	AMR_OPT_OCTET_ALIGN = (1 << 0),
	AMR_OPT_CRC = (1 << 1),
	AMR_OPT_MODE_CHANGE_NEIGHBOR = (1 << 2),
	AMR_OPT_ROBUST_SORTING = (1 << 3)
} amr_flag_t;

typedef enum {
	AMR_BITRATE_475 = 0,
	AMR_BITRATE_515,
	AMR_BITRATE_590,
	AMR_BITRATE_670,
	AMR_BITRATE_740,
	AMR_BITRATE_795,
	AMR_BITRATE_1020,
	AMR_BITRATE_1220
} amr_bitrate_t;

#define SWITCH_AMR_SID_FRAME_TYPE 8
#define SWITCH_AMR_NO_DATA_TOC ((15 << 3) | (1 << 2))
#define SWITCH_AMR_CMR_NONE 15

/* a frame in the storage format of the codec: a byte with FT and Q, then up to 31 bytes */
#define SWITCH_AMR_OUT_MAX_SIZE 33

struct amr_context {
	void *encoder_state;
	void *decoder_state;
	uint16_t enc_modes;
	/* the mode-set of the received fmtp (0: none, any mode): mode requests outside it are ignored */
	uint16_t peer_modes;
	/* _sid_suppressed() as last read, and the calls left before it is read again */
	switch_bool_t sid_suppressed;
	uint32_t sid_suppressed_ttl;
	switch_byte_t enc_mode;
	uint32_t change_period;
	switch_byte_t flags;
	int debug;
	switch_byte_t cmr;
	struct amr_cmr_slot *session_cmr;
	uint32_t id;
	switch_byte_t cur_mode;
	uint32_t frames;
	/* enc_mode lowered or raised by adjust-bitrate (kept across switch_core_codec_reset) */
	switch_bool_t adjusted;
	uint32_t concealed;
	/* RTP timestamp right after the frames of the last decoded payload */
	uint32_t next_ts;
	switch_bool_t next_ts_valid;
	/* destroyed, kept on the codec for its re-init (switch_core_codec_reset) */
	switch_bool_t destroyed;
	struct amr_framing {
		switch_byte_t octet_align;
		uint16_t answer_modes;
		uint16_t enc_modes;
		/* the mode-set the peer signalled (0: none) */
		uint16_t peer_modes;
		switch_byte_t neighbor;
		uint32_t period;
		/* crc / robust-sorting offered (as 0): returned in the answer */
		switch_byte_t returned;
	} framing;
	/* the last frame decoded was a SID (no speech frame since): the far end is in DTX */
	switch_bool_t in_dtx;
};

#define SWITCH_AMR_DEFAULT_BITRATE AMR_BITRATE_1220

static const int switch_amr_frame_sizes[] = {12, 13, 15, 17, 19, 20, 26, 31, 5, 0, 0, 0, 0, 0, 0, 0};
static const int switch_amr_frame_bits[] = {95, 103, 118, 134, 148, 159, 204, 244, 39, 0, 0, 0, 0, 0, 0, 0};

#define SWITCH_AMR_MAX_FRAMES 12 /* per payload: 240 ms */

/* FT 9-14 are not AMR (other codecs' SIDs, reserved): the payload is discarded (RFC 4867 4.3.2);
 * 15 (NO_DATA) is valid and carries no bits */
#define invalid_frame_type (index >= SWITCH_AMR_MODES && index != 0xf)

/* mode-set entry: a speech mode 0-7, else -1 */
static int amr_parse_mode(const char *str)
{
	char *end;
	long mode;

	while (*str == ' ') str++;
	if (*str < '0' || *str > '9') return -1;
	mode = strtol(str, &end, 10);
	while (*end == ' ') end++;
	return (*end || mode > SWITCH_AMR_MODES - 2) ? -1 : (int) mode;
}

static switch_bool_t amr_mode_allowed(struct amr_context *context, int mode)
{
	return (mode >= 0 && mode < SWITCH_AMR_MODES - 1 && (context->enc_modes & (1 << mode))) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* highest allowed mode not above mode, else the lowest allowed mode */
static switch_byte_t amr_clamp_mode(struct amr_context *context, int mode)
{
	int m;

	for (m = mode; m >= 0; m--) {
		if (amr_mode_allowed(context, m)) return (switch_byte_t) m;
	}
	for (m = mode + 1; m < SWITCH_AMR_MODES - 1; m++) {
		if (amr_mode_allowed(context, m)) return (switch_byte_t) m;
	}
	return context->enc_mode;
}

/* mode-change-neighbor: one allowed mode per step; mode-change-period N: steps at every Nth frame */
static switch_byte_t amr_next_mode(struct amr_context *context, switch_byte_t target)
{
	int m = target, step;

	if (context->cur_mode >= SWITCH_AMR_MODES - 1) {
		context->cur_mode = target;
	} else if (context->cur_mode != target && (context->change_period < 2 || context->frames % context->change_period == 0)) {
		if (switch_test_flag(context, AMR_OPT_MODE_CHANGE_NEIGHBOR)) {
			step = target > context->cur_mode ? 1 : -1;
			for (m = context->cur_mode + step; m != target && !amr_mode_allowed(context, m); m += step);
		}
		context->cur_mode = (switch_byte_t) m;
	}
	context->frames++;

	return context->cur_mode;
}

/* CMR handoff from the session read codec to the session write codec: session memory, atomic access;
 * owner: id of the codec that published it */
struct amr_cmr_slot {
	switch_atomic_t cmr;
	switch_atomic_t owner;
};

static uint32_t amr_next_id = 0;

static struct amr_cmr_slot *amr_session_cmr(switch_codec_t *codec, struct amr_context *context)
{
	switch_channel_t *channel;
	struct amr_cmr_slot *shared;

	if (context->session_cmr || !codec->session) {
		return context->session_cmr;
	}

	channel = switch_core_session_get_channel(codec->session);
	switch_mutex_lock(global_lock);
	if (!(shared = switch_channel_get_private(channel, "mod_amr_cmr"))) {
		shared = switch_core_session_alloc(codec->session, sizeof(*shared));
		switch_atomic_set(&shared->cmr, SWITCH_AMR_CMR_NONE);
		switch_atomic_set(&shared->owner, 0);
		switch_channel_set_private(channel, "mod_amr_cmr", shared);
	}
	if (!context->id && !(context->id = ++amr_next_id)) {
		context->id = ++amr_next_id;
	}
	switch_mutex_unlock(global_lock);
	context->session_cmr = shared;

	return shared;
}

/* CMR 15: no mode request; the session read codec publishes it for the session write codec */
static void amr_store_cmr(switch_codec_t *codec, struct amr_context *context, uint8_t cmr)
{
	struct amr_cmr_slot *shared;

	context->cmr = cmr;

	if (codec->session && codec == switch_core_session_get_read_codec(codec->session) && (shared = amr_session_cmr(codec, context))) {
		switch_atomic_set(&shared->owner, context->id);
		switch_atomic_set(&shared->cmr, cmr);
	}
}

/* a received CMR: not a speech mode or 15 (no request), or outside the mode-set the peer signalled:
 * ignored, the previous request stays (RFC 4867 4.3.1). A mode of that mode-set that we do not encode
 * (mode-set-overwrite) caps the encoder at the highest allowed mode not above it */
static void amr_set_cmr(switch_codec_t *codec, struct amr_context *context, uint8_t cmr)
{
	if (cmr != SWITCH_AMR_CMR_NONE &&
		(cmr >= SWITCH_AMR_MODES - 1 || (context->peer_modes && !(context->peer_modes & (1 << cmr))))) {
		return;
	}

	amr_store_cmr(codec, context, cmr);
}

static uint32_t amr_bits(const uint8_t *buf, uint32_t pos, int n)
{
	uint32_t v = 0;

	for (; n > 0; n--, pos++) {
		v = (v << 1) | ((buf[pos / 8] >> (7 - pos % 8)) & 1);
	}
	return v;
}

/* the frames of a payload, RFC 4867 4.3 (bandwidth efficient) and 4.4 (octet aligned), in the
 * storage format of the decoder: a byte with FT and Q, then the frame bits; the number of frames
 * and the bytes they take (*used), 0 if the payload is not valid. *unusual: a frame has Q=0, or
 * octet aligned, a reserved or padding bit is set (senders set them to 0) */
static int amr_unpack(const uint8_t *payload, uint32_t len, switch_bool_t oa, uint8_t frames[][SWITCH_AMR_OUT_MAX_SIZE], uint32_t *used,
					  switch_bool_t *unusual)
{
	uint8_t tocs[SWITCH_AMR_MAX_FRAMES];
	uint32_t pos = oa ? 8 : 4, total = len * 8;
	int n = 0, f, i, index, bits;

	*unusual = (oa && len && (payload[0] & 0x0f)) ? SWITCH_TRUE : SWITCH_FALSE;

	/* ToC: F, FT, Q (6 bits; padded to 8 when octet aligned) */
	do {
		if (n == SWITCH_AMR_MAX_FRAMES || pos + 6 > total) {
			return 0;
		}
		tocs[n] = (uint8_t) amr_bits(payload, pos, 6);
		if (!(tocs[n] & 0x01) || (oa && amr_bits(payload, pos + 6, 2))) {
			*unusual = SWITCH_TRUE;
		}
		pos += oa ? 8 : 6;
		index = (tocs[n] >> 1) & 0x0f;
		if (invalid_frame_type) {
			return 0;
		}
	} while (tocs[n++] & 0x20);

	for (f = 0; f < n; f++) {
		index = (tocs[f] >> 1) & 0x0f;
		bits = switch_amr_frame_bits[index];
		if (pos + bits > total) {
			return 0;
		}
		memset(frames[f], 0, SWITCH_AMR_OUT_MAX_SIZE);
		frames[f][0] = (uint8_t) ((tocs[f] & 0x1f) << 2);
		for (i = 0; i < bits; i++, pos++) {
			if ((payload[pos / 8] >> (7 - pos % 8)) & 1) {
				frames[f][1 + i / 8] |= (uint8_t) (0x80 >> (i % 8));
			}
		}
		/* octet aligned: each frame padded to a byte */
		if (oa && (pos & 7)) {
			if (amr_bits(payload, pos, 8 - (pos & 7))) {
				*unusual = SWITCH_TRUE;
			}
			pos = (pos + 7) & ~7U;
		}
	}
	*used = (pos + 7) / 8;

	return n;
}

/* amr_unpack, and the payload ends with its frames: up to 3 more bytes, or RTP padding (count in the
 * last byte, RFC 3550 5.1, also unusual); 0 if not (RFC 4867 4.5.1: the packet SHOULD be discarded) */
static int amr_unpack_valid(const uint8_t *payload, uint32_t len, switch_bool_t oa, uint8_t frames[][SWITCH_AMR_OUT_MAX_SIZE], switch_bool_t *unusual)
{
	uint32_t used = 0;
	int n = amr_unpack(payload, len, oa, frames, &used, unusual);

	if (n && len > used + 3) {
		if (payload[len - 1] != len - used) {
			n = 0;
		}
		*unusual = SWITCH_TRUE;
	}

	return n;
}

static void amr_put_bits(uint8_t *buf, uint32_t *pos, uint32_t value, int n)
{
	for (; n > 0; n--, (*pos)++) {
		if ((value >> (n - 1)) & 1) {
			buf[*pos / 8] |= (uint8_t) (0x80 >> (*pos % 8));
		}
	}
}

/* frames in the storage format of the encoder (as amr_unpack makes them) as a payload with CMR 15,
 * RFC 4867 4.3 (bandwidth efficient) and 4.4 (octet aligned); its length. payload: room for
 * 1 + n * SWITCH_AMR_OUT_MAX_SIZE bytes */
static uint32_t amr_pack(uint8_t frames[][SWITCH_AMR_OUT_MAX_SIZE], int n, switch_bool_t oa, uint8_t *payload)
{
	uint32_t pos = 0;
	int f, i, bits;

	memset(payload, 0, 1 + n * SWITCH_AMR_OUT_MAX_SIZE);
	/* CMR, then the 4 reserved bits when octet aligned */
	amr_put_bits(payload, &pos, SWITCH_AMR_CMR_NONE, 4);
	if (oa) {
		pos += 4;
	}
	/* ToC: F, FT, Q (padded to 8 bits when octet aligned) */
	for (f = 0; f < n; f++) {
		amr_put_bits(payload, &pos, ((f < n - 1) << 5) | ((frames[f][0] >> 2) & 0x1f), 6);
		if (oa) {
			pos += 2;
		}
	}
	for (f = 0; f < n; f++) {
		bits = switch_amr_frame_bits[(frames[f][0] >> 3) & 0x0f];
		for (i = 0; i < bits; i++) {
			amr_put_bits(payload, &pos, (frames[f][1 + i / 8] >> (7 - i % 8)) & 1, 1);
		}
		/* octet aligned: each frame padded to a byte */
		if (oa) {
			pos = (pos + 7) & ~7U;
		}
	}

	return (pos + 7) / 8;
}

static switch_bool_t switch_amr_info(switch_codec_t *codec, unsigned char *encoded_buf, int encoded_data_len, int payload_format, char *print_text)
{
	uint8_t *tocs;
	int framesz, index, not_last_frame, q, ft;
	uint32_t toc;

	if (!encoded_buf) {
		return SWITCH_FALSE;
	}
	if (encoded_data_len < 2) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_ERROR,
			"%s: Invalid AMR payload size: %d\n", print_text, encoded_data_len);
		return SWITCH_FALSE;
	}

	/* payload format can be OA (octet-aligned) or BE (bandwidth efficient)*/
	if (payload_format) {
		/* OA */
		encoded_buf++; /* CMR skip */
		tocs = encoded_buf;
		index = (tocs[0] >> 3) & 0x0f;
		if (invalid_frame_type) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_ERROR, "%s (OA): Invalid TOC 0x%x\n", print_text, index);
			return SWITCH_FALSE;
		}
		framesz = switch_amr_frame_sizes[index];
		if (encoded_data_len < framesz + 2) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_ERROR,
				"%s (OA): Invalid frame size: %d\n", print_text, encoded_data_len);
			return SWITCH_FALSE;
		}
		not_last_frame = (tocs[0] >> 7) & 1;
		q = (tocs[0] >> 2) & 1;
		ft = tocs[0] >> 3;
		ft &= 0x0f; /* Frame Type, without F */
	} else {
		/* BE: the ToC (F, FT, Q) follows the 4 CMR bits */
		toc = amr_bits(encoded_buf, 4, 6);
		not_last_frame = (toc >> 5) & 1;
		q = toc & 1;
		ft = (toc >> 1) & 0x0f;
		index = ft;
		if (invalid_frame_type) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_ERROR, "%s (BE): Invalid TOC 0x%x\n", print_text, index);
			return SWITCH_FALSE;
		}
		framesz = switch_amr_frame_sizes[index];
		if (encoded_data_len * 8 < switch_amr_frame_bits[index] + 10) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_ERROR,
				"%s (BE): Invalid frame size: %d\n", print_text, encoded_data_len);
			return SWITCH_FALSE;
		}
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_DEBUG, 
			"%s (%s): FT: [0x%x] Q: [0x%x] Frame flag: [%d]\n",
			print_text, payload_format ? "OA":"BE", ft, q, not_last_frame);
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_DEBUG, 
			"%s (%s): AMR encoded voice payload sz: [%d] : | encoded_data_len: [%d]\n", 
			print_text, payload_format ? "OA":"BE", framesz, encoded_data_len);

	return SWITCH_TRUE;
}
#endif

static switch_status_t amr_parse_fmtp_cb(const char *fmtp, switch_codec_fmtp_t *codec_fmtp)
{
	/* invite-prefer-oa/-be: IGNORE skips this payload type of an offer with several AMR ones */
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Considering fmtp %s\n", fmtp);

	if (!zstr(fmtp)) {
		int x, argc;
		char *argv[SWITCH_AMR_MAX_FMTP_PARAMS];
		char *fmtp_dup = strdup(fmtp);

		/* If there is no octet-align param on fmtp then default is 0 (bandwidth efficient), 1 with force-oa */
		int oa = (globals.force_oa && !globals.force_be) ? 1 : 0;

		if (!fmtp_dup) {
			return SWITCH_STATUS_FALSE;
		}

		argc = switch_separate_string(fmtp_dup, ';', argv, (sizeof(argv) / sizeof(argv[0])));
		for (x = 0; x < argc; x++) {
			char *data = argv[x];
			char *arg;
			while (*data == ' ') {
				data++;
			}

			if ((arg = strchr(data, '='))) {
				*arg++ = '\0';
				amr_trim_key(data);
				while (*arg == ' ') arg++;

				if (!strcasecmp(data, "octet-align")) {
					oa = switch_true(arg);
				}
			}
		}
		free(fmtp_dup);

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "AMR fmtp mode: %s\n", oa ? "octet aligned" : "bandwidth efficient");
		if ((oa == 0 && globals.invite_prefer_oa) || (oa == 1 && globals.invite_prefer_be)) {
			return SWITCH_STATUS_IGNORE;
		}
	}

	/* FALSE: as if there were no callback */
	return SWITCH_STATUS_FALSE;
}

#ifndef AMR_PASSTHROUGH
/* answered and encoded mode-sets for an offered one (0: none offered): mirror the offer,
 * else answer the configured mode-set (default-bitrate when none is configured, or with
 * mode-set-overwrite and mode-set-overwrite-with-default-bitrate) and encode within both,
 * else within the offer */
static void amr_mode_sets(uint16_t offered, uint16_t *answer_modes, uint16_t *enc_modes)
{
	if (offered && !globals.mode_set_overwrite) {
		*answer_modes = *enc_modes = offered;
		return;
	}

	*answer_modes = globals.enc_modes;
	if (!*answer_modes || (globals.mode_set_overwrite && globals.mode_set_overwrite_with_default_bitrate)) {
		*answer_modes = (uint16_t) (1 << globals.default_bitrate);
	}

	*enc_modes = *answer_modes;
	if (offered) {
		*enc_modes = (offered & *answer_modes) ? (offered & *answer_modes) : offered;
	}
}

/* octet-align when the fmtp does not state it: 0 (RFC 4867 8.1), 1 with force-oa (and not force-be).
 * The same for offers and answers, the codec of a session and its media bug copy, and the core's
 * matching (matches_fmtp), so that the matched implementation is the one the codec runs */
static switch_byte_t amr_default_octet_align(void)
{
	return (globals.force_oa && !globals.force_be) ? 1 : 0;
}

/* what the running codec does with an fmtp: octet-align after force-oa/force-be,
 * answered and encoded mode-sets, mode-change-neighbor, mode-change-period (0 below 2),
 * crc / robust-sorting to return */
static void amr_fmtp_framing(const char *fmtp, struct amr_framing *framing)
{
	char *argv[SWITCH_AMR_MAX_FMTP_PARAMS], *m_argv[SWITCH_AMR_MAX_FMTP_PARAMS];
	char *fmtp_dup;
	int argc, m_argc, x, y, mode;
	switch_bool_t octet_align_given = SWITCH_FALSE;
	uint16_t offered = 0;

	memset(framing, 0, sizeof(*framing));

	if (!zstr(fmtp) && (fmtp_dup = strdup(fmtp))) {
		argc = switch_separate_string(fmtp_dup, ';', argv, (sizeof(argv) / sizeof(argv[0])));
		for (x = 0; x < argc; x++) {
			char *data = argv[x], *arg;

			while (*data == ' ') data++;
			if (!(arg = strchr(data, '='))) continue;
			*arg++ = '\0';
			amr_trim_key(data);
			while (*arg == ' ') arg++;
			if (!strcasecmp(data, "octet-align")) {
				octet_align_given = SWITCH_TRUE;
				framing->octet_align = switch_true(arg) ? 1 : 0;
			} else if (!strcasecmp(data, "mode-change-neighbor")) {
				framing->neighbor = atoi(arg) ? 1 : 0;
			} else if (!strcasecmp(data, "mode-change-period")) {
				framing->period = atoi(arg) > 0 ? (uint32_t) atoi(arg) : 0;
			} else if (!strcasecmp(data, "crc")) {
				framing->returned |= AMR_OPT_CRC;
			} else if (!strcasecmp(data, "robust-sorting")) {
				framing->returned |= AMR_OPT_ROBUST_SORTING;
			} else if (!strcasecmp(data, "mode-set")) {
				m_argc = switch_separate_string(arg, ',', m_argv, (sizeof(m_argv) / sizeof(m_argv[0])));
				for (y = 0; y < m_argc; y++) {
					if ((mode = amr_parse_mode(m_argv[y])) >= 0) {
						offered |= (1 << mode);
					}
				}
			}
		}
		free(fmtp_dup);
	}

	if (!octet_align_given) {
		framing->octet_align = amr_default_octet_align();
	}
	if (framing->period < 2) {
		framing->period = 0;
	}
	framing->peer_modes = offered;
	amr_mode_sets(offered, &framing->answer_modes, &framing->enc_modes);
}

static int extract_octet_align(const char *fmtp, int unstated);

/* the implementation of the payload format the codec runs (the one whose fmtp states that
 * octet-align): the core passes payloads between two codecs of one implementation untranscoded */
static void amr_set_implementation(switch_codec_t *codec, int octet_align)
{
	const switch_codec_implementation_t *impl;

	if (!codec->codec_interface || !codec->implementation || extract_octet_align(codec->implementation->fmtp, 0) == octet_align) {
		return;
	}
	for (impl = codec->codec_interface->implementations; impl; impl = impl->next) {
		if (impl->init == codec->implementation->init && impl->microseconds_per_packet == codec->implementation->microseconds_per_packet &&
			impl->number_of_channels == codec->implementation->number_of_channels && extract_octet_align(impl->fmtp, 0) == octet_align) {
			codec->implementation = impl;
			return;
		}
	}
}
#endif

static switch_status_t switch_amr_init(switch_codec_t *codec, switch_codec_flag_t flags, const switch_codec_settings_t *codec_settings)
{
#ifdef AMR_PASSTHROUGH
	codec->flags |= SWITCH_CODEC_FLAG_PASSTHROUGH;
	codec->flags |= SWITCH_CODEC_FLAG_NATIVE_DTX;
	if (codec->fmtp_in) {
		codec->fmtp_out = switch_core_strdup(codec->memory_pool, codec->fmtp_in);
	}

	return SWITCH_STATUS_SUCCESS;
#else
	struct amr_context *context = codec->private_info;
	int encoding, decoding;
	int x, i, argc, fmtptmp_pos;
	char *argv[SWITCH_AMR_MAX_FMTP_PARAMS];
	char fmtptmp[SWITCH_AMR_FMTP_SIZE];
	char *fmtp_dup = NULL;
	switch_core_session_t *session = codec->session;
	switch_bool_t octet_align_given = SWITCH_FALSE;
	uint16_t answer_modes;
	/* switch_core_codec_reset keeps the encoder's mode state and the received mode request */
	struct {
		switch_bool_t valid;
		switch_byte_t cur_mode, enc_mode, cmr;
		uint32_t frames;
		switch_bool_t adjusted;
	} kept = { 0 };

	encoding = (flags & SWITCH_CODEC_FLAG_ENCODE);
	decoding = (flags & SWITCH_CODEC_FLAG_DECODE);

	/* switch_core_codec_reset: re-init after destroy, on the same pool; reuse what it allocated */
	if (context && context->destroyed) {
		kept.valid = SWITCH_TRUE;
		kept.cur_mode = context->cur_mode;
		kept.enc_mode = context->enc_mode;
		kept.cmr = context->cmr;
		kept.frames = context->frames;
		kept.adjusted = context->adjusted;
		memset(context, 0, sizeof(*context));
		context->destroyed = SWITCH_TRUE;
		context->cmr = context->cur_mode = SWITCH_AMR_CMR_NONE;
	} else {
		context = NULL;
	}

	if (!(encoding || decoding) || (!context && !(context = switch_core_alloc(codec->memory_pool, sizeof(struct amr_context))))) {
		return SWITCH_STATUS_FALSE;
	} else {

		/* "mode" may mean two different things:
		 * "Octet Aligned" or "Bandwidth Efficient" encoding mode ,
		 * or the actual bitrate  which is set with FMTP param "mode-set". */
		/* https://tools.ietf.org/html/rfc4867 */

		context->enc_mode = globals.default_bitrate;

		/* octet-align = 0  - per RFC - if there's no `octet-align` FMTP value then BE is employed */
		switch_clear_flag(context, AMR_OPT_OCTET_ALIGN);

		if (codec->fmtp_in) {
			fmtp_dup = strdup(codec->fmtp_in);
			switch_assert(fmtp_dup);

			argc = switch_separate_string(fmtp_dup, ';', argv, (sizeof(argv) / sizeof(argv[0])));

			for (x = 0; x < argc; x++) {
				char *data = argv[x];
				char *arg;

				while (*data && *data == ' ') {
					data++;
				}

				if ((arg = strchr(data, '='))) {
					*arg++ = '\0';
					amr_trim_key(data);
					while (*arg == ' ') arg++;
					if (!strcasecmp(data, "octet-align")) {
						octet_align_given = SWITCH_TRUE;
						if (switch_true(arg)) {
							switch_set_flag(context, AMR_OPT_OCTET_ALIGN);
						} else {
							switch_clear_flag(context, AMR_OPT_OCTET_ALIGN);
						}
					} else if (!strcasecmp(data, "mode-change-neighbor")) {
						if (atoi(arg)) {
							switch_set_flag(context, AMR_OPT_MODE_CHANGE_NEIGHBOR);
						} else {
							switch_clear_flag(context, AMR_OPT_MODE_CHANGE_NEIGHBOR);
						}
					} else if (!strcasecmp(data, "crc") || !strcasecmp(data, "robust-sorting")) {
						/* only 0 is matched (has_unsupported_option); returned in the answer, RFC 4867 8.3.1 */
						switch_set_flag(context, !strcasecmp(data, "crc") ? AMR_OPT_CRC : AMR_OPT_ROBUST_SORTING);
					} else if (!strcasecmp(data, "mode-change-period")) {
						int period = atoi(arg);

						context->change_period = period > 0 ? (uint32_t) period : 0;
					} else if (!strcasecmp(data, "mode-set")) {
						int y, m_argc;
						char *m_argv[SWITCH_AMR_MAX_FMTP_PARAMS];

						m_argc = switch_separate_string(arg, ',', m_argv, (sizeof(m_argv) / sizeof(m_argv[0])));

						for (y = 0; y < m_argc; y++) {
							int mode = amr_parse_mode(m_argv[y]);

							if (mode < 0) {
								continue;
							}
							context->enc_modes |= (1 << mode);
							context->enc_mode = (switch_byte_t) mode;
						}
					}
				}
			}

			free(fmtp_dup);
		}

		/* force-oa / force-be only when the fmtp does not state octet-align */
		if (!octet_align_given && amr_default_octet_align()) {
			switch_set_flag(context, AMR_OPT_OCTET_ALIGN);
		}
		amr_set_implementation(codec, switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? 1 : 0);

		context->peer_modes = context->enc_modes;
		amr_mode_sets(context->enc_modes, &answer_modes, &context->enc_modes);

		fmtptmp_pos = switch_snprintf(fmtptmp, sizeof(fmtptmp), "mode-set=");
		for (i = 0; SWITCH_AMR_MODES-1 > i; ++i) {
			if (answer_modes & (1 << i)) {
				fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, (size_t) fmtptmp_pos > strlen("mode-set=") ? ",%d" : "%d", i);
			}
			/* the highest mode we may encode */
			if (context->enc_modes & (1 << i)) {
				context->enc_mode = (switch_byte_t) i;
			}
		}
		/* a mode adjust-bitrate chose stays (within the new mode-set) */
		if (kept.valid && kept.adjusted) {
			context->enc_mode = amr_clamp_mode(context, kept.enc_mode);
			context->adjusted = SWITCH_TRUE;
		}

		if (globals.adjust_bitrate) {
			switch_set_flag(codec, SWITCH_CODEC_FLAG_HAS_ADJ_BITRATE);
		}

		if (!globals.volte) {
			fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, ";octet-align=%d",
					switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? 1 : 0);
		} else {
			fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, ";octet-align=%d;max-red=0;mode-change-capability=2",
					switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? 1 : 0);
		}

		if (switch_test_flag(context, AMR_OPT_CRC)) {
			fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, ";crc=0");
		}
		if (switch_test_flag(context, AMR_OPT_ROBUST_SORTING)) {
			fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, ";robust-sorting=0");
		}

		if (!zstr(globals.fmtp_extra)) {
			fmtptmp_pos += switch_snprintf(fmtptmp + fmtptmp_pos, sizeof(fmtptmp) - fmtptmp_pos, "; %s", globals.fmtp_extra);
		}

		if (globals.silence_supp_off) {
			if (session) {
				switch_media_handle_t *smh;

				switch_channel_set_variable(switch_core_session_get_channel(session), "suppress_cng", "true");
				/* the variable alone reaches the media flag only when RTP starts, after the first answer */
				if ((smh = switch_core_session_get_media_handle(session))) {
					switch_media_handle_set_media_flag(smh, SCMF_SUPPRESS_CNG);
				}
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Turning CNG off (silence suppression off, suppress_cng=true) due to silence-supp-off=true\n");
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "silence-supp-off: no session for suppress_cng\n");
			}
		}

		codec->fmtp_out = switch_core_strdup(codec->memory_pool, fmtptmp);

		context->encoder_state = NULL;
		context->decoder_state = NULL;

		/* no DTX: the encoder sends no SID frames */
		if ((encoding && !(context->encoder_state = Encoder_Interface_init(0))) || (decoding && !(context->decoder_state = Decoder_Interface_init()))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "AMR: cannot create the %s\n", context->encoder_state || !encoding ? "decoder" : "encoder");
			if (context->encoder_state) {
				Encoder_Interface_exit(context->encoder_state);
				context->encoder_state = NULL;
			}
			context->destroyed = SWITCH_TRUE;
			context->cmr = context->cur_mode = SWITCH_AMR_CMR_NONE;
			context->adjusted = SWITCH_FALSE;
			codec->private_info = context;
			return SWITCH_STATUS_FALSE;
		}

		context->cmr = SWITCH_AMR_CMR_NONE;
		context->sid_suppressed_ttl = 0;
		amr_fmtp_framing(codec->fmtp_in, &context->framing);
		context->cur_mode = SWITCH_AMR_CMR_NONE;
		context->destroyed = SWITCH_FALSE;
		codec->flags |= SWITCH_CODEC_FLAG_NATIVE_DTX | SWITCH_CODEC_FLAG_CHECK_PASSTHROUGH;
		codec->private_info = context;

		/* after a reset the encoder goes on from the mode it sent (mode-change-neighbor and
		 * -period hold across it), and a received mode request stays until the next one, also
		 * when the new mode-set does not have it */
		if (kept.valid) {
			if (kept.cur_mode < SWITCH_AMR_MODES - 1) {
				context->cur_mode = amr_clamp_mode(context, kept.cur_mode);
				context->frames = kept.frames;
			}
			if (kept.cmr != SWITCH_AMR_CMR_NONE) {
				amr_store_cmr(codec, context, kept.cmr);
			}
		}

		return SWITCH_STATUS_SUCCESS;
	}
#endif
}

static switch_status_t switch_amr_destroy(switch_codec_t *codec)
{
#ifndef AMR_PASSTHROUGH
	struct amr_context *context = codec->private_info;

	if (!context) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (context->encoder_state) {
		Encoder_Interface_exit(context->encoder_state);
		context->encoder_state = NULL;
	}
	if (context->decoder_state) {
		Decoder_Interface_exit(context->decoder_state);
		context->decoder_state = NULL;
	}
	/* the request ends with the read codec that received it, unless another one published since */
	if (context->session_cmr && switch_atomic_read(&context->session_cmr->owner) == context->id) {
		switch_atomic_set(&context->session_cmr->cmr, SWITCH_AMR_CMR_NONE);
	}
	/* kept for switch_core_codec_reset, which calls init next on the same pool;
	 * switch_core_codec_destroy clears the codec */
	context->destroyed = SWITCH_TRUE;
#endif
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t switch_amr_encode(switch_codec_t *codec,
										   switch_codec_t *other_codec,
										   void *decoded_data,
										   uint32_t decoded_data_len,
										   uint32_t decoded_rate, void *encoded_data, uint32_t *encoded_data_len, uint32_t *encoded_rate,
										   unsigned int *flag)
{
#ifdef AMR_PASSTHROUGH
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "This codec is only usable in passthrough mode!\n");
	return SWITCH_STATUS_FALSE;
#else
	struct amr_context *context = codec->private_info;
	uint8_t frames[1][SWITCH_AMR_OUT_MAX_SIZE];
	uint8_t payload[1 + SWITCH_AMR_OUT_MAX_SIZE];
	/* the encoder filters its input in place: it gets a copy, the caller's audio stays as it is */
	int16_t pcm[160] = { 0 };
	uint32_t len;
	switch_byte_t mode, cmr;
	struct amr_cmr_slot *shared;

	if (!context || context->destroyed) {
		return SWITCH_STATUS_FALSE;
	}

	/* one frame (20 ms) per payload, as negotiated (ptime); less than 20 ms padded with silence */
	memcpy(pcm, decoded_data, decoded_data_len < sizeof(pcm) ? decoded_data_len : sizeof(pcm));

	mode = context->enc_mode;
	cmr = (shared = amr_session_cmr(codec, context)) ? (switch_byte_t) switch_atomic_read(&shared->cmr) : context->cmr;
	if (cmr < SWITCH_AMR_MODES - 1) {
		switch_byte_t requested = amr_clamp_mode(context, cmr);

		if (requested < mode) {
			mode = requested;
		}
	}
	mode = amr_next_mode(context, mode);

	if (Encoder_Interface_Encode(context->encoder_state, (enum Mode) mode, pcm, frames[0], 0) < 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "AMR encoder: Encoder_Interface_Encode() ERROR!\n");
		return SWITCH_STATUS_FALSE;
	}

	len = amr_pack(frames, 1, switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? SWITCH_TRUE : SWITCH_FALSE, payload);
	memcpy(encoded_data, payload, len);
	*encoded_data_len = len;

	if (switch_atomic_read(&global_debug)) {
		switch_amr_info(codec, encoded_data, *encoded_data_len, switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? 1 : 0, "AMR encoder");
	}

	return SWITCH_STATUS_SUCCESS;

#endif
}

static switch_status_t switch_amr_decode(switch_codec_t *codec,
										   switch_codec_t *other_codec,
										   void *encoded_data,
										   uint32_t encoded_data_len,
										   uint32_t encoded_rate, void *decoded_data, uint32_t *decoded_data_len, uint32_t *decoded_rate,
										   unsigned int *flag)
{
#ifdef AMR_PASSTHROUGH
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "This codec is only usable in passthrough mode!\n");
	return SWITCH_STATUS_FALSE;
#else
	struct amr_context *context = codec->private_info;
	uint8_t frames[SWITCH_AMR_MAX_FRAMES][SWITCH_AMR_OUT_MAX_SIZE], other[SWITCH_AMR_MAX_FRAMES][SWITCH_AMR_OUT_MAX_SIZE];
	uint8_t *payload = encoded_data;
	switch_bool_t oa, unusual = SWITCH_FALSE, other_unusual = SWITCH_FALSE;
	uint32_t frame_bytes = codec->implementation->decoded_bytes_per_packet;
	uint32_t room = *decoded_data_len < frame_bytes ? frame_bytes : *decoded_data_len;
	int n, other_n, f, skip = 0, frame_type;
	switch_frame_t *frame = codec->cur_frame;
	uint32_t next_ts = 0;

	if (!context || context->destroyed) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "AMR decoder: Invalid context\n");
		goto decode_error;
	}

	/* an empty slot between the far end's SIDs (SWITCH_CODEC_FLAG_NATIVE_DTX): the decoder continues the comfort noise
	 * of the last SID (NO_DATA, TS 26.093). Without a SID since the last speech frame it is a gap, not DTX: no audio */
	if (flag && (*flag & SFF_CNG) && !encoded_data_len) {
		if (!context->in_dtx) {
			*decoded_data_len = 0;
			return SWITCH_STATUS_BREAK;
		}
		frames[0][0] = SWITCH_AMR_NO_DATA_TOC;
		Decoder_Interface_Decode(context->decoder_state, frames[0], (int16_t *) decoded_data, 0);
		*decoded_data_len = frame_bytes;
		return SWITCH_STATUS_SUCCESS;
	}

	/* a packet the jitter buffer lost (the payload that comes with it is not the lost one), or no
	 * payload: a lost frame, which the decoder conceals and mutes step by step (TS 26.091). Repeating
	 * the last frame instead measured worse: it updates the decoder's predictors twice */
	if ((flag && (*flag & SFF_PLC)) || !encoded_data_len) {
		goto lost;
	}

	/* the negotiated format, else the other one: right after a re-INVITE changed the format the
	 * far end may still send the old one. Some payloads are valid in both formats (an octet aligned
	 * mode 0-2 frame reads as a bandwidth efficient mode 0 frame with Q=0): the other format is
	 * taken when it reads as an ordinary payload and the negotiated one does not; a payload valid
	 * in neither as an ordinary one is not guessed at */
	oa = switch_test_flag(context, AMR_OPT_OCTET_ALIGN) ? SWITCH_TRUE : SWITCH_FALSE;
	n = amr_unpack_valid(payload, encoded_data_len, oa, frames, &unusual);
	if (!n || unusual) {
		other_n = amr_unpack_valid(payload, encoded_data_len, !oa, other, &other_unusual);
		if (other_n && !other_unusual) {
			n = other_n;
			memcpy(frames, other, sizeof(frames));
			oa = !oa;
			if (switch_atomic_read(&global_debug)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_DEBUG, "AMR decoder: decoded a payload in the other format\n");
			}
		}
		if (!n) {
			goto conceal;
		}
	}

	if (switch_atomic_read(&global_debug)) {
		switch_amr_info(codec, payload, encoded_data_len, oa ? 1 : 0, "AMR decoder");
	}

	/* no more audio than the RTP timestamps advance: frames at timestamps the previous payload
	 * already covered are not decoded, the last frame always is */
	if (frame) {
		int32_t overlap = (int32_t) (context->next_ts - frame->timestamp);

		if (context->next_ts_valid && overlap > 0) {
			skip = (int) (overlap / (int32_t) codec->implementation->samples_per_packet);
			if (skip > n - 1) {
				skip = n - 1;
			}
		}
		next_ts = frame->timestamp + (uint32_t) n * codec->implementation->samples_per_packet;
	}

	if ((uint32_t) (n - skip) * frame_bytes > room) {
		goto conceal;
	}
	if (frame) {
		context->next_ts = next_ts;
		context->next_ts_valid = SWITCH_TRUE;
	}

	/* the CMR is in the first 4 bits in both payload formats; a media bug decodes with a copy of
	 * the read codec, without a session: the request is the one of the codec of the frame */
	if (frame && frame->codec && frame->codec != codec && frame->codec->implementation &&
		frame->codec->implementation->decode == codec->implementation->decode &&
		frame->codec->private_info && !((struct amr_context *) frame->codec->private_info)->destroyed) {
		amr_set_cmr(frame->codec, frame->codec->private_info, payload[0] >> 4);
	} else {
		amr_set_cmr(codec, context, payload[0] >> 4);
	}

	for (f = skip; f < n; f++) {
		frame_type = (frames[f][0] >> 3) & 0x0f;
		/* Q=0: bad frame (bfi), decoded like a lost frame (opencore has no SPEECH_BAD/SID_BAD input) */
		Decoder_Interface_Decode(context->decoder_state, frames[f], (int16_t *) ((uint8_t *) decoded_data + (f - skip) * frame_bytes),
								 frame_type <= SWITCH_AMR_SID_FRAME_TYPE && !(frames[f][0] & 0x04));

		/* SPEECH_LOST and NO_DATA leave it as it is */
		if (frame_type == SWITCH_AMR_SID_FRAME_TYPE && (frames[f][0] & 0x04)) {
			context->in_dtx = SWITCH_TRUE;
		} else if (frame_type < SWITCH_AMR_SID_FRAME_TYPE) {
			context->in_dtx = SWITCH_FALSE;
		}
	}
	*decoded_data_len = (n - skip) * frame_bytes;

	return SWITCH_STATUS_SUCCESS;

conceal:
	/* undecodable payload: treat as a lost frame */
	if (context->concealed++ % 250 == 0) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_WARNING, "AMR decoder: %u undecodable payloads concealed\n", context->concealed);
	}
	if (switch_atomic_read(&global_debug)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(codec->session), SWITCH_LOG_DEBUG, "AMR decoder: undecodable payload of %u bytes\n", encoded_data_len);
	}

lost:
	frames[0][0] = SWITCH_AMR_NO_DATA_TOC;
	Decoder_Interface_Decode(context->decoder_state, frames[0], (int16_t *) decoded_data, 0);
	*decoded_data_len = frame_bytes;
	return SWITCH_STATUS_SUCCESS;

decode_error:
	/* Check if codec reset is in progress to prevent call termination */
	if (switch_test_flag(codec, SWITCH_CODEC_FLAG_RESET_PENDING)) {
		return SWITCH_STATUS_NOOP;
	}
	return SWITCH_STATUS_FALSE;
#endif
}

#ifndef AMR_PASSTHROUGH
/* SID frames not wanted toward this codec's peer: silence-supp-off, or suppress_cng on its session */
static switch_bool_t amr_sid_suppressed(switch_codec_t *codec)
{
	switch_media_handle_t *smh;

	if (globals.silence_supp_off) {
		return SWITCH_TRUE;
	}
	if (!codec->session) {
		return SWITCH_FALSE;
	}
	if (switch_channel_var_true(switch_core_session_get_channel(codec->session), "suppress_cng")) {
		return SWITCH_TRUE;
	}

	return ((smh = switch_core_session_get_media_handle(codec->session)) && switch_media_handle_test_media_flag(smh, SCMF_SUPPRESS_CNG)) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* amr_sid_suppressed() for the per-frame passthrough checks, read again about once a second */
static switch_bool_t amr_sid_suppressed_cached(switch_codec_t *codec)
{
	struct amr_context *context = codec->private_info;

	if (!context) {
		return amr_sid_suppressed(codec);
	}
	if (!context->sid_suppressed_ttl) {
		context->sid_suppressed = amr_sid_suppressed(codec);
		context->sid_suppressed_ttl = 50;
	}
	context->sid_suppressed_ttl--;

	return context->sid_suppressed;
}

/* payloads from this codec's peer pass untranscoded to other's peer (same implementation): every mode we
 * answered is in other's mode-set, and other takes SID frames or this peer sends none */
static switch_bool_t amr_passes_to(switch_codec_t *codec, struct amr_context *context, switch_codec_t *other)
{
	struct amr_context *other_context = other->private_info;

	if (!other_context || other_context->destroyed) {
		return SWITCH_TRUE;
	}
	if (other_context->peer_modes && (context->framing.answer_modes & ~other_context->peer_modes)) {
		return SWITCH_FALSE;
	}

	return (amr_sid_suppressed_cached(other) && !amr_sid_suppressed_cached(codec)) ? SWITCH_FALSE : SWITCH_TRUE;
}

static switch_status_t switch_amr_control(switch_codec_t *codec,
										   switch_codec_control_command_t cmd,
										   switch_codec_control_type_t ctype,
										   void *cmd_data,
										   switch_codec_control_type_t atype,
										   void *cmd_arg,
										   switch_codec_control_type_t *rtype,
										   void **ret_data)
{
	struct amr_context *context = codec->private_info;
	int debug = (int) switch_atomic_read(&global_debug);

	if (!context || context->destroyed) {
		return SWITCH_STATUS_FALSE;
	}

	switch(cmd) {
	case SCC_DEBUG:
		{
			int32_t level = *((uint32_t *) cmd_data);
			context->debug = level;
		}
		break;
	case SCC_CODEC_SPECIFIC:
		{
			const char *command = (const char *) cmd_data;

			if (!zstr(command) && !strcasecmp(command, "fmtp_changes_framing") && rtype && ret_data) {
				struct amr_framing framing;

				amr_fmtp_framing((const char *) cmd_arg, &framing);
				*rtype = SCCT_STRING;
				*ret_data = (void *) ((framing.octet_align != context->framing.octet_align || framing.answer_modes != context->framing.answer_modes ||
									   framing.enc_modes != context->framing.enc_modes || framing.peer_modes != context->framing.peer_modes ||
									   framing.neighbor != context->framing.neighbor ||
									   framing.period != context->framing.period || framing.returned != context->framing.returned) ? "true" : "false");
			} else if (!zstr(command) && !strcasecmp(command, "in_dtx") && rtype && ret_data) {
				/* whether an empty slot decodes as comfort noise (SWITCH_CODEC_FLAG_NATIVE_DTX), without decoding one */
				*rtype = SCCT_STRING;
				*ret_data = (void *) (context->in_dtx ? "true" : "false");
			} else if (!zstr(command) && !strcasecmp(command, "passes_to") && cmd_arg && rtype && ret_data) {
				*rtype = SCCT_STRING;
				*ret_data = (void *) (amr_passes_to(codec, context, (switch_codec_t *) cmd_arg) ? "true" : "false");
			} else if (!zstr(command) && !strcasecmp(command, "transcodes_dtx_to") && rtype && ret_data) {
				/* the encoder sends no SID frames */
				*rtype = SCCT_STRING;
				*ret_data = (void *) "false";
			}
		}
		break;
	case SCC_AUDIO_ADJUST_BITRATE:
		{
			const char *cmd = (const char *)cmd_data;
			int mode;

			if (zstr(cmd)) {
				break;
			} else if (!strcasecmp(cmd, "increase")) {
				for (mode = context->enc_mode + 1; mode < SWITCH_AMR_MODES - 1 && !amr_mode_allowed(context, mode); mode++);
				if (mode < SWITCH_AMR_MODES - 1) {
					context->enc_mode = (switch_byte_t) mode;
				}
			} else if (!strcasecmp(cmd, "decrease")) {
				for (mode = context->enc_mode - 1; mode >= 0 && !amr_mode_allowed(context, mode); mode--);
				if (mode >= 0) {
					context->enc_mode = (switch_byte_t) mode;
				}
			} else if (!strcasecmp(cmd, "default")) {
				context->enc_mode = amr_clamp_mode(context, globals.default_bitrate);
			} else if (!strcasecmp(cmd, "minimum")) {
				context->enc_mode = amr_clamp_mode(context, 0);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "AMR encoder: unknown bitrate adjustment '%s' ignored\n", cmd);
				break;
			}
			context->adjusted = SWITCH_TRUE;

			if (debug || context->debug) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "AMR encoder: Adjusting mode to %d (%s)\n", context->enc_mode, cmd);
			}
		}
		break;
	default:
		break;
	}

	return SWITCH_STATUS_SUCCESS;
}
#endif

#ifndef AMR_PASSTHROUGH
/* octet-align of an fmtp; unstated: when it does not state it */
static int extract_octet_align(const char *fmtp, int unstated)
{
	int oa = unstated;
	int argc;
	char *argv[SWITCH_AMR_MAX_FMTP_PARAMS];
	char *fmtp_dup;

	if (zstr(fmtp)) return oa;

	fmtp_dup = strdup(fmtp);
	if (!fmtp_dup) return oa;

	argc = switch_separate_string(fmtp_dup, ';', argv, (int)(sizeof(argv) / sizeof(argv[0])));
	for (int i = 0; i < argc; ++i) {
		char *data = argv[i];
		char *arg;
		while (*data == ' ') data++;
		arg = strchr(data, '=');
		if (arg) {
			*arg++ = '\0';
			amr_trim_key(data);
			while (*arg == ' ') arg++;
			if (!strcasecmp(data, "octet-align")) {
				oa = switch_true(arg);
			}
		}
	}

	switch_safe_free(fmtp_dup);
	return oa;
}

/* crc and robust-sorting other than 0 are not supported, nor interleaving (its presence means
 * interleaving, RFC 4867 8.1), nor a mode-set without a speech mode 0-7 (RFC 4867 8.3.1: return the
 * mode-set unmodified or reject; other entries of a mode-set are dropped instead). More than one
 * channel is stated in a=rtpmap, which the core does not pass here; "channels" in the fmtp is not a
 * valid parameter and is rejected as well */
static switch_bool_t has_unsupported_option(const char *fmtp)
{
	switch_bool_t unsupported = SWITCH_FALSE;
	int argc, m_argc, y, modes;
	char *argv[SWITCH_AMR_MAX_FMTP_PARAMS], *m_argv[SWITCH_AMR_MAX_FMTP_PARAMS];
	char *fmtp_dup;

	if (zstr(fmtp) || !(fmtp_dup = strdup(fmtp))) return SWITCH_FALSE;

	argc = switch_separate_string(fmtp_dup, ';', argv, (int)(sizeof(argv) / sizeof(argv[0])));
	for (int i = 0; i < argc && !unsupported; ++i) {
		char *data = argv[i];
		char *arg;
		while (*data == ' ') data++;
		if (!(arg = strchr(data, '='))) continue;
		*arg++ = '\0';
		amr_trim_key(data);
		while (*arg == ' ') arg++;
		if (!strcasecmp(data, "interleaving")) {
			unsupported = SWITCH_TRUE;
		} else if (!strcasecmp(data, "crc") || !strcasecmp(data, "robust-sorting")) {
			unsupported = atoi(arg) != 0;
		} else if (!strcasecmp(data, "channels")) {
			unsupported = atoi(arg) > 1;
		} else if (!strcasecmp(data, "mode-set") && *arg) {
			m_argc = switch_separate_string(arg, ',', m_argv, (int)(sizeof(m_argv) / sizeof(m_argv[0])));
			for (y = 0, modes = 0; y < m_argc; y++) {
				modes += amr_parse_mode(m_argv[y]) >= 0;
			}
			unsupported = !modes;
		}
	}

	switch_safe_free(fmtp_dup);
	return unsupported;
}

static switch_status_t matches_fmtp(const char *fmtp, const char *codec_fmtp)
{
	/* one is the far end's fmtp, the other an implementation's, in either order (the core calls it
	 * both ways); an implementation's states octet-align, so force-oa applies to the far end's */
	int oa1 = extract_octet_align(fmtp, amr_default_octet_align());
	int oa2 = extract_octet_align(codec_fmtp, amr_default_octet_align());

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "AMR fmtp: %s, codec_fmtp: %s\n", switch_str_nil(fmtp), switch_str_nil(codec_fmtp));

	if (has_unsupported_option(fmtp) || has_unsupported_option(codec_fmtp)) {
		return SWITCH_STATUS_FALSE;
	}

	return (oa1 == oa2) ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}
#endif

static char *generate_fmtp(switch_memory_pool_t *pool , int octet_align)
{
	char buf[SWITCH_AMR_FMTP_SIZE] = { 0 };
#ifndef AMR_PASSTHROUGH
	int i = 0, j =0;
#endif

	snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "octet-align=%d; ", octet_align);

#ifndef AMR_PASSTHROUGH
	if (globals.enc_modes && !(globals.mode_set_overwrite && globals.mode_set_overwrite_with_default_bitrate)) {
			for (i = 0; SWITCH_AMR_MODES-1 > i; ++i) {
				if (globals.enc_modes & (1 << i)) {
					j++;
					snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), j > 1 ? ",%d" : "mode-set=%d", i);
				}
			}
	} else {
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "mode-set=%d", globals.default_bitrate);
	}
	snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "; ");

	if (globals.volte) {
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "max-red=0; mode-change-capability=2; ");
	}
#endif

	if (!zstr(globals.fmtp_extra)) {
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s", globals.fmtp_extra);
	}

	if (end_of(buf) == ' ') {
		*(end_of_p(buf) - 1) = '\0';
	}

	return switch_core_strdup(pool, buf);
}

#ifndef AMR_PASSTHROUGH

#define AMR_DEBUG_SYNTAX "<on|off>"
SWITCH_STANDARD_API(mod_amr_debug)
{
	if (zstr(cmd)) {
		stream->write_function(stream, "-USAGE: %s\n", AMR_DEBUG_SYNTAX);
	} else {
		if (!strcasecmp(cmd, "on")) {
			switch_atomic_set(&global_debug, 1);
			stream->write_function(stream, "AMR Debug: on\n");
		} else if (!strcasecmp(cmd, "off")) {
			switch_atomic_set(&global_debug, 0);
			stream->write_function(stream, "AMR Debug: off\n");
		} else {
			stream->write_function(stream, "-USAGE: %s\n", AMR_DEBUG_SYNTAX);
		}
	}
	return SWITCH_STATUS_SUCCESS;
}
#endif

static void mod_amr_configuration_snprintf(void) {
	char modes[100] = { 0 };
	int i = 0, j = 0;
	int debug = (int) switch_atomic_read(&global_debug);

	snprintf(modes + strlen(modes), sizeof(modes) - strlen(modes), "[");
	for (i = 0; SWITCH_AMR_MODES-1 > i; ++i) {
		if (globals.enc_modes & (1 << i)) {
			j++;
			snprintf(modes + strlen(modes), sizeof(modes) - strlen(modes), j > 1 ? ",%d" : "%d", i);
		}
	}
	snprintf(modes + strlen(modes), sizeof(modes) - strlen(modes), "]");

	snprintf(AMR_CONFIGURATION, sizeof(AMR_CONFIGURATION),
			"modes: %s, "
			"mode-set-overwrite: %d, "
			"mode-set-overwrite-with-default-bitrate: %d, "
			"default-bitrate: %d, "
			"volte: %d, "
			"adjust-bitrate: %d, "
			"force-oa: %d, "
			"force-be: %d, "
			"invite-prefer-oa: %d, "
			"invite-prefer-be: %d, "
			"fmtp-extra: [%s], "
			"debug: %d, "
			"silence-supp-off: %d\n",
			modes,
			globals.mode_set_overwrite,
			globals.mode_set_overwrite_with_default_bitrate,
			globals.default_bitrate,
			globals.volte,
			globals.adjust_bitrate,
			globals.force_oa,
			globals.force_be,
			globals.invite_prefer_oa,
			globals.invite_prefer_be,
			!zstr(globals.fmtp_extra) ? globals.fmtp_extra : "",
			debug,
			globals.silence_supp_off
	);
}

#define AMR_SHOW_SYNTAX ""
SWITCH_STANDARD_API(mod_amr_show)
{
	if (stream && stream->write_function) {
		/* AMR_CONFIGURATION is shared */
		switch_mutex_lock(global_lock);
		mod_amr_configuration_snprintf();
		stream->write_function(stream, "%s", AMR_CONFIGURATION);
		switch_mutex_unlock(global_lock);
	}
	return SWITCH_STATUS_SUCCESS;
}

/* Registration */
SWITCH_MODULE_LOAD_FUNCTION(mod_amr_load)
{
	switch_codec_interface_t *codec_interface;
	char *default_fmtp_oa = NULL;
	char *default_fmtp_be = NULL;
	switch_api_interface_t *commands_api_interface;

#ifndef AMR_PASSTHROUGH
	char *cf = "amr.conf";
	switch_xml_t cfg, xml, settings, param;

	memset(&globals, 0, sizeof(globals));
	switch_atomic_set(&global_debug, 0);
	globals.default_bitrate = SWITCH_AMR_DEFAULT_BITRATE;
	globals.mode_set_overwrite_with_default_bitrate = 1;

	if ((xml = switch_xml_open_cfg(cf, &cfg, NULL))) {
		if ((settings = switch_xml_child(cfg, "settings"))) {
			for (param = switch_xml_child(settings, "param"); param; param = param->next) {
				char *var = (char *) switch_xml_attr_soft(param, "name");
				char *val = (char *) switch_xml_attr_soft(param, "value");
				if (!strcasecmp(var, "default-bitrate")) {
					int mode = amr_parse_mode(val);

					if (mode < 0) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "AMR: invalid default-bitrate %s, keeping %d\n", val, globals.default_bitrate);
					} else {
						globals.default_bitrate = (switch_byte_t) mode;
					}
				}
				if (!strcasecmp(var, "volte")) {
					/* 3GPP TS 26.114 (MTSI) */
					globals.volte = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "adjust-bitrate")) {
					globals.adjust_bitrate = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "force-oa")) {
					globals.force_oa = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "force-be")) {
					globals.force_be = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "mode-set-overwrite")) {
					globals.mode_set_overwrite = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "mode-set-overwrite-with-default-bitrate")) {
					globals.mode_set_overwrite_with_default_bitrate = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "invite-prefer-oa")) {
					globals.invite_prefer_oa = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "invite-prefer-be")) {
					globals.invite_prefer_be = (switch_byte_t) switch_true(val);
				}
				if (!strcasecmp(var, "mode-set")) {
					int y, m_argc;
					char *m_argv[SWITCH_AMR_MAX_FMTP_PARAMS];
					/* split a copy: val belongs to the shared XML tree */
					char *modes = switch_core_strdup(pool, val);

					m_argc = switch_separate_string(modes, ',', m_argv, (sizeof(m_argv) / sizeof(m_argv[0])));
					for (y = 0; y < m_argc; y++) {
						int mode = amr_parse_mode(m_argv[y]);

						if (mode < 0) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "AMR: invalid mode-set entry '%s' ignored\n", m_argv[y]);
							continue;
						}
						globals.enc_modes |= (1 << mode);
					}
				}
				if (!strcasecmp(var, "debug")) {
					switch_atomic_set(&global_debug, switch_true(val) ? 1 : 0);
				}
				if (!strcasecmp(var, "fmtp-extra")) {
					globals.fmtp_extra = switch_core_strdup(pool, val);
					switch_assert(globals.fmtp_extra);
				}
				if (!strcasecmp(var, "silence-supp-off")) {
					globals.silence_supp_off = (switch_byte_t) switch_true(val);
				}
			}
		}
	}

	if (xml) {
		switch_xml_free(xml);
	}
#endif

	/* connect my internal structure to the blank pointer passed to me */
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

#ifndef AMR_PASSTHROUGH
	SWITCH_ADD_API(commands_api_interface, "amr_debug", "Set AMR Debug", mod_amr_debug, AMR_DEBUG_SYNTAX);

	switch_console_set_complete("add amr_debug on");
	switch_console_set_complete("add amr_debug off");
#endif
	SWITCH_ADD_API(commands_api_interface, "amr_show", "Show AMR configuration", mod_amr_show, AMR_SHOW_SYNTAX);

	SWITCH_ADD_CODEC(codec_interface, "AMR");
	codec_interface->parse_fmtp = amr_parse_fmtp_cb;

	default_fmtp_oa = generate_fmtp(pool, 1);

	switch_core_codec_add_implementation(pool, codec_interface,
										 SWITCH_CODEC_TYPE_AUDIO, 96, "AMR", default_fmtp_oa,
										 8000, 8000, 12200, 20000, 160, 320, 0, 1, 1,
										 switch_amr_init, switch_amr_encode, switch_amr_decode, switch_amr_destroy);
#ifndef AMR_PASSTHROUGH
	codec_interface->implementations->codec_control = switch_amr_control;
	codec_interface->implementations->matches_fmtp = matches_fmtp;
#endif

	default_fmtp_be = generate_fmtp(pool, 0);

	switch_core_codec_add_implementation(pool, codec_interface,
										 SWITCH_CODEC_TYPE_AUDIO, 97, "AMR", default_fmtp_be,
										 8000, 8000, 12200, 20000, 160, 320, 0, 1, 1,
										 switch_amr_init, switch_amr_encode, switch_amr_decode, switch_amr_destroy);
#ifndef AMR_PASSTHROUGH
	codec_interface->implementations->codec_control = switch_amr_control;
	codec_interface->implementations->matches_fmtp = matches_fmtp;
#endif

	switch_mutex_init(&global_lock, SWITCH_MUTEX_NESTED, pool);
	mod_amr_configuration_snprintf();
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "AMR config: %s", AMR_CONFIGURATION);

	/* indicate that the module should continue to be loaded */
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_amr_unload) {
	switch_mutex_destroy(global_lock);
	global_lock = NULL;
	return SWITCH_STATUS_SUCCESS;
}

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
