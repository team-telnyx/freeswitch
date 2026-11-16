/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2021, Anthony Minessale II <anthm@freeswitch.org>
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
 * Dragos Oancea <dragos@signalwire.com>
 *
 *
 * test_amrwb.c -- tests mod_amrwb
 *
 */

#ifndef AMRWB_PASSTHROUGH
#include <switch.h>
#include <stdlib.h>
#include <math.h>
#include <poll.h>

#include <test/switch_test.h>

static switch_status_t amrwb_init(switch_codec_t *codec, const char *fmtp, uint32_t flags, switch_memory_pool_t *pool)
{
	switch_codec_settings_t codec_settings = {{ 0 }};

	return switch_core_codec_init(codec, "AMR-WB", "mod_amrwb", fmtp, 16000, 20, 1, flags, &codec_settings, pool);
}

static switch_bool_t amrwb_nonzero(const unsigned char *pcm, uint32_t len)
{
	uint32_t i;

	for (i = 0; i < len; i++) {
		if (pcm[i]) return SWITCH_TRUE;
	}
	return SWITCH_FALSE;
}

static double amrwb_rms(const unsigned char *pcm, uint32_t len)
{
	const int16_t *s = (const int16_t *) pcm;
	double sum = 0;
	uint32_t i, n = len / 2;

	for (i = 0; i < n; i++) {
		sum += (double) s[i] * s[i];
	}
	return n ? sqrt(sum / n) : 0;
}

/* the codec's answer to "in_dtx": the core asks before leaving an empty slot to the decoder */
static switch_bool_t amrwb_in_dtx(switch_codec_t *codec)
{
	switch_codec_control_type_t rtype = SCCT_NONE;
	void *ret = NULL;

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "in_dtx", SCCT_NONE, NULL, &rtype, &ret);
	return (rtype == SCCT_STRING && ret && !strcmp((const char *) ret, "true")) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* an empty slot: what the core asks a native DTX decoder to fill between silence descriptors */
static switch_status_t amrwb_decode_empty_slot(switch_codec_t *codec, unsigned char *out, uint32_t *out_len)
{
	unsigned char none[1] = { 0 };
	uint32_t rate = 16000;
	unsigned int flag = SFF_CNG;

	*out_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
	return switch_core_codec_decode(codec, NULL, none, 0, 16000, out, out_len, &rate, &flag);
}

/* decode the same five frames of a 440 Hz tone on both decoders */
static void amrwb_prime(switch_codec_t *a, switch_codec_t *b, const char *fmtp, switch_memory_pool_t *pool)
{
	switch_codec_t encoder = { 0 };
	int16_t pcm[320];
	unsigned char frame[SWITCH_RECOMMENDED_BUFFER_SIZE], out[SWITCH_RECOMMENDED_BUFFER_SIZE];
	uint32_t frame_len, out_len, rate = 16000;
	unsigned int flag = 0;
	int f, i;

	amrwb_init(&encoder, fmtp, SWITCH_CODEC_FLAG_ENCODE, pool);
	for (f = 0; f < 5; f++) {
		for (i = 0; i < 320; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * (f * 320 + i) / 16000.0));
		frame_len = sizeof(frame);
		switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frame, &frame_len, &rate, &flag);
		out_len = sizeof(out);
		switch_core_codec_decode(a, NULL, frame, frame_len, 16000, out, &out_len, &rate, &flag);
		out_len = sizeof(out);
		switch_core_codec_decode(b, NULL, frame, frame_len, 16000, out, &out_len, &rate, &flag);
	}
	switch_core_codec_destroy(&encoder);
}

/* after the same history, a decoder decodes payload exactly as it decodes a lost frame */
static switch_bool_t amrwb_decodes_as_lost(const char *fmtp, const unsigned char *payload, uint32_t len, switch_memory_pool_t *pool)
{
	static const unsigned char lost_be[] = { 0xf7, 0x40 };
	static const unsigned char lost_oa[] = { 0xf0, 0x74 };
	switch_codec_t codec = { 0 }, reference = { 0 };
	unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 }, ref[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
	uint32_t out_len = sizeof(out), ref_len = sizeof(ref), rate = 16000;
	unsigned int flag = 0;
	switch_bool_t oa = strstr(fmtp, "octet-align=1") ? SWITCH_TRUE : SWITCH_FALSE;
	switch_status_t status, ref_status;

	amrwb_init(&codec, fmtp, SWITCH_CODEC_FLAG_DECODE, pool);
	amrwb_init(&reference, fmtp, SWITCH_CODEC_FLAG_DECODE, pool);
	/* same speech history first, so concealment output is not silence */
	amrwb_prime(&codec, &reference, fmtp, pool);
	status = switch_core_codec_decode(&codec, NULL, (void *) payload, len, 16000, out, &out_len, &rate, &flag);
	ref_status = switch_core_codec_decode(&reference, NULL, (void *) (oa ? lost_oa : lost_be), 2, 16000, ref, &ref_len, &rate, &flag);
	switch_core_codec_destroy(&codec);
	switch_core_codec_destroy(&reference);

	return (status == SWITCH_STATUS_SUCCESS && ref_status == SWITCH_STATUS_SUCCESS && out_len == 640 && out_len == ref_len &&
			!memcmp(out, ref, out_len) && amrwb_nonzero(ref, ref_len)) ? SWITCH_TRUE : SWITCH_FALSE;
}

static const int amrwb_test_frame_bits[] = {132, 177, 253, 285, 317, 365, 397, 461, 477, 40, 0, 0, 0, 0, 0, 0};

static void amrwb_put_bits(unsigned char *buf, uint32_t *pos, uint32_t value, int n)
{
	while (n--) {
		if ((value >> n) & 1) buf[*pos / 8] |= (unsigned char) (0x80 >> (*pos % 8));
		(*pos)++;
	}
}

/* one payload (RFC 4867 4.3/4.4) with the frames of octet-aligned single-frame payloads; its length */
static uint32_t amrwb_payload(unsigned char frames[][64], int n, switch_bool_t oa, unsigned char *out, uint32_t out_size)
{
	uint32_t pos = 0;
	int f, i, ft;

	memset(out, 0, out_size);
	amrwb_put_bits(out, &pos, 15, 4);
	if (oa) pos += 4;
	for (f = 0; f < n; f++) {
		amrwb_put_bits(out, &pos, ((f < n - 1) << 5) | ((frames[f][1] >> 2) & 0x1f), 6);
		if (oa) pos += 2;
	}
	for (f = 0; f < n; f++) {
		ft = (frames[f][1] >> 3) & 0x0f;
		for (i = 0; i < amrwb_test_frame_bits[ft]; i++) {
			amrwb_put_bits(out, &pos, (frames[f][2 + i / 8] >> (7 - i % 8)) & 1, 1);
		}
		if (oa) pos = (pos + 7) & ~7U;
	}

	return (pos + 7) / 8;
}

static void amrwb_adjust(switch_codec_t *codec, const char *how)
{
	switch_core_codec_control(codec, SCC_AUDIO_ADJUST_BITRATE, SCCT_STRING, (void *) how, SCCT_NONE, NULL, NULL, NULL);
}

/* two fresh decoders produce the same audio for two payloads */
static switch_bool_t amrwb_decode_same(const char *fmtp, const unsigned char *a, uint32_t a_len, const unsigned char *b, uint32_t b_len, switch_memory_pool_t *pool)
{
	switch_codec_t ca = { 0 }, cb = { 0 };
	unsigned char out_a[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 }, out_b[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
	uint32_t len_a = sizeof(out_a), len_b = sizeof(out_b), rate = 16000;
	unsigned int flag = 0;
	switch_status_t sa, sb;

	amrwb_init(&ca, fmtp, SWITCH_CODEC_FLAG_DECODE, pool);
	amrwb_init(&cb, fmtp, SWITCH_CODEC_FLAG_DECODE, pool);
	sa = switch_core_codec_decode(&ca, NULL, (void *) a, a_len, 16000, out_a, &len_a, &rate, &flag);
	sb = switch_core_codec_decode(&cb, NULL, (void *) b, b_len, 16000, out_b, &len_b, &rate, &flag);
	switch_core_codec_destroy(&ca);
	switch_core_codec_destroy(&cb);

	return (sa == SWITCH_STATUS_SUCCESS && sb == SWITCH_STATUS_SUCCESS && len_a == len_b && !memcmp(out_a, out_b, len_a)) ? SWITCH_TRUE : SWITCH_FALSE;
}

static int amrwb_warning_lines = 0;
static int amrwb_ft_ok_lines = 0, amrwb_ft_bad_lines = 0;
static volatile int amrwb_log_marks = 0;

#define AMRWB_LOG_MARK "amrwb test: log mark"

/* counts the module's concealment WARNINGs and the debug lines with the frame type of a SID */
static switch_status_t amrwb_watch_log(const switch_log_node_t *node, switch_log_level_t level)
{
	if (node->level <= SWITCH_LOG_WARNING && node->data && strstr(node->data, "undecodable payloads concealed")) amrwb_warning_lines++;
	if (node->data && strstr(node->data, "AMRWB decoder (OA): FT: [0x9]")) amrwb_ft_ok_lines++;
	if (node->data && strstr(node->data, "AMRWB decoder (OA): FT: [0x19]")) amrwb_ft_bad_lines++;
	if (node->data && strstr(node->data, AMRWB_LOG_MARK)) amrwb_log_marks++;
	return SWITCH_STATUS_SUCCESS;
}

/* the logger is asynchronous: wait until it delivered everything logged so far */
/* FALSE if the logger did not deliver what was logged so far in time */
static switch_bool_t amrwb_log_sync(void)
{
	int want = amrwb_log_marks + 1, i;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, AMRWB_LOG_MARK "\n");
	for (i = 0; i < 1000 && amrwb_log_marks < want; i++) {
		switch_yield(10000);
	}
	return amrwb_log_marks >= want ? SWITCH_TRUE : SWITCH_FALSE;
}

static switch_bool_t amrwb_log_watch_start(void)
{
	switch_bool_t synced;

	/* a test that failed before amrwb_log_watch_stop left it bound */
	switch_log_unbind_logger(amrwb_watch_log);
	switch_log_bind_logger(amrwb_watch_log, SWITCH_LOG_DEBUG, SWITCH_FALSE);
	synced = amrwb_log_sync();
	amrwb_warning_lines = amrwb_ft_ok_lines = amrwb_ft_bad_lines = 0;
	return synced;
}

static switch_bool_t amrwb_log_watch_stop(void)
{
	switch_bool_t synced = amrwb_log_sync();

	switch_log_unbind_logger(amrwb_watch_log);
	return synced;
}

/* frame type of the payload the encoder produces for 20 ms of silence */
static int amrwb_encoded_ft(switch_codec_t *codec, switch_bool_t octet_aligned)
{
	int16_t pcm[320] = { 0 };
	unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
	uint32_t encoded_len = sizeof(encoded), rate = 16000;
	unsigned int flag = 0;

	if (switch_core_codec_encode(codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}

	return octet_aligned ? (encoded[1] >> 3) & 0x0f : ((encoded[0] & 0x07) << 1) | (encoded[1] >> 7);
}

/* encodes a frame of silence, then reports it sent with RTP timestamp ts as the core does; its frame type */
static int amrwb_encode_sent(switch_codec_t *codec, uint32_t ts)
{
	int ft = amrwb_encoded_ft(codec, SWITCH_TRUE);

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "sent", SCCT_INT, &ts, NULL, NULL);
	return ft;
}

/* encodes one frame: fst_check_int_equals evaluates its arguments twice */
#define amrwb_check_ft(codec, oa, expected) do { int ft_ = amrwb_encoded_ft((codec), (oa)); fst_check_int_equals(ft_, (expected)); } while (0)

/* any value with side effects (a negotiation): fst_check_int_equals evaluates its arguments twice */
#define amrwb_check_int(expr, expected) do { int v_ = (int) (expr); fst_check_int_equals(v_, (expected)); } while (0)
struct amrwb_cmr_feeder {
	switch_codec_t *reader;
	int frames;
};

/* decodes frames with CMR 0, 1, 2 in turn on the session read codec */
static void *SWITCH_THREAD_FUNC amrwb_cmr_feeder_run(switch_thread_t *thread, void *obj)
{
	struct amrwb_cmr_feeder *feeder = (struct amrwb_cmr_feeder *) obj;
	unsigned char payload[2] = { 0x00, 0x7c };
	unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
	uint32_t out_len, rate = 16000;
	unsigned int flag = 0;
	int i;

	for (i = 0; i < feeder->frames; i++) {
		payload[0] = (unsigned char) ((i % 3) << 4);
		out_len = sizeof(out);
		switch_core_codec_decode(feeder->reader, NULL, payload, sizeof(payload), 16000, out, &out_len, &rate, &flag);
	}

	return NULL;
}

/* a session with its own AMR-WB read and write codecs */
static switch_core_session_t *amrwb_cmr_session(switch_codec_t *reader, switch_codec_t *writer, switch_memory_pool_t *pool)
{
	switch_core_session_t *session = NULL;
	switch_call_cause_t cause;

	if (switch_ivr_originate(NULL, &session, &cause, "null/amrwb-cmr-handoff", 0, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}
	if (amrwb_init(writer, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, pool) != SWITCH_STATUS_SUCCESS ||
		amrwb_init(reader, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, pool) != SWITCH_STATUS_SUCCESS) {
		switch_core_codec_destroy(writer);
		switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(session);
		return NULL;
	}
	switch_core_session_unset_read_codec(session);
	switch_core_session_unset_write_codec(session);
	switch_core_session_set_write_codec(session, writer);
	switch_core_session_set_read_codec(session, reader);
	writer->session = reader->session = session;

	return session;
}

/* codecs that used the session go before it */
static void amrwb_cmr_session_end(switch_core_session_t *session, switch_codec_t *a, switch_codec_t *b)
{
	switch_core_session_unset_read_codec(session);
	switch_core_session_unset_write_codec(session);
	switch_core_codec_destroy(a);
	switch_core_codec_destroy(b);
	switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
	switch_core_session_rwunlock(session);
}

/* amrwb_show contains text */
static switch_bool_t amrwb_show_has(const char *text)
{
	switch_stream_handle_t stream = { 0 };
	switch_bool_t found;

	SWITCH_STANDARD_STREAM(stream);
	switch_api_execute("amrwb_show", "", NULL, &stream);
	found = (stream.data && strstr((char *) stream.data, text)) ? SWITCH_TRUE : SWITCH_FALSE;
	switch_safe_free(stream.data);

	return found;
}

/* the codec's answer to "fmtp_changes_framing", NULL if none */
static const char *amrwb_changes_framing(switch_codec_t *codec, const char *fmtp)
{
	switch_codec_control_type_t rtype = SCCT_NONE;
	void *ret = NULL;

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "fmtp_changes_framing", SCCT_STRING, (void *) fmtp, &rtype, &ret);
	return rtype == SCCT_STRING ? (const char *) ret : NULL;
}

static const char *amrwb_conf_settings;

static switch_xml_t amrwb_conf_lookup(const char *section, const char *tag_name, const char *key_name, const char *key_value, switch_event_t *params, void *user_data)
{
	char *xml;
	switch_xml_t conf;

	if (!key_value || strcmp(key_value, "amrwb.conf")) return NULL;
	xml = switch_mprintf("<document type=\"freeswitch/xml\"><section name=\"configuration\">"
						 "<configuration name=\"amrwb.conf\"><settings>%s</settings></configuration></section></document>", amrwb_conf_settings);
	conf = switch_xml_parse_str_dynamic(xml, SWITCH_FALSE);
	return conf;
}

/* reload mod_amrwb with the given settings, or with freeswitch.xml when NULL */
/* a test left a non-default configuration (also when it failed): the teardown reloads freeswitch.xml */
static switch_bool_t amrwb_conf_changed = SWITCH_FALSE;

static switch_status_t amrwb_reload(const char *settings)
{
	switch_xml_binding_t *binding = NULL;
	const char *err = NULL;
	switch_status_t status;
	int i;

	/* codecs of sessions that just ended may still hold the module */
	for (i = 0; i < 1000 && switch_loadable_module_unload_module(SWITCH_GLOBAL_dirs.mod_dir, "mod_amrwb", SWITCH_FALSE, &err) != SWITCH_STATUS_SUCCESS; i++) {
		switch_yield(10000);
	}
	if (settings) {
		amrwb_conf_settings = settings;
		switch_xml_bind_search_function_ret(amrwb_conf_lookup, SWITCH_XML_SECTION_CONFIG, NULL, &binding);
	}
	status = switch_loadable_module_load_module(SWITCH_GLOBAL_dirs.mod_dir, "mod_amrwb", SWITCH_TRUE, &err);
	if (binding) {
		switch_xml_unbind_search_function(&binding);
	}
	if (status == SWITCH_STATUS_SUCCESS) {
		amrwb_conf_changed = settings ? SWITCH_TRUE : SWITCH_FALSE;
	} else {
		amrwb_conf_changed = SWITCH_TRUE;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "amrwb test: reloading mod_amrwb failed: %s\n", switch_str_nil(err));
	}
	return status;
}

/* the largest frame a write-replace bug saw */
static uint32_t amrwb_max_write_len = 0;

static switch_bool_t amrwb_write_len_bug(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	if (type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
		switch_frame_t *frame = switch_core_media_bug_get_write_replace_frame(bug);

		if (frame && frame->datalen > amrwb_max_write_len) {
			amrwb_max_write_len = frame->datalen;
		}
	}
	return SWITCH_TRUE;
}

/* telephone-event payload type of our offers, 0 none */
static int amrwb_te = 0;

/* SDP through the core: a session with AMR-WB media */
static switch_status_t amrwb_session_media(switch_core_session_t *session, const char *strict)
{
	switch_media_handle_t *media_handle = NULL;
	switch_core_media_params_t *mparams;

	if (strict) {
		switch_channel_set_variable(switch_core_session_get_channel(session), "telnyx-strict-codec-match", strict);
	}
	mparams = switch_core_session_alloc(session, sizeof(switch_core_media_params_t));
	mparams->inbound_codec_string = switch_core_session_strdup(session, "AMR-WB");
	mparams->outbound_codec_string = switch_core_session_strdup(session, "AMR-WB");
	mparams->rtpip = switch_core_session_strdup(session, "127.0.0.1");
	if (amrwb_te) {
		mparams->dtmf_type = DTMF_2833;
		mparams->te = (switch_payload_t) amrwb_te;
	}
	if (switch_media_handle_create(&media_handle, session, mparams) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}
	return switch_core_media_prepare_codecs(session, SWITCH_FALSE);
}

/* the far end's answer on payload type pt (answer_fmtp: its fmtp, NULL none), negotiated as sdp_type (early media
 * comes as SDP_OFFER); the octet-align the read codec runs, -1 if negotiation failed */
static int amrwb_answer_on(switch_core_session_t *session, int pt, const char *answer_fmtp, switch_sdp_type_t sdp_type)
{
	char answer[512];
	uint8_t proceed = 0;
	switch_codec_t *read_codec;

	switch_snprintf(answer, sizeof(answer),
		"v=0\r\n"
		"o=- 2 1 IN IP4 198.51.100.2\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=audio 56220 RTP/AVP %d\r\n"
		"c=IN IP4 198.51.100.2\r\n"
		"a=rtpmap:%d AMR-WB/16000\r\n"
		"%s"
		"a=sendrecv\r\n", pt, pt, answer_fmtp ? switch_core_session_sprintf(session, "a=fmtp:%d %s\r\n", pt, answer_fmtp) : "");
	if (switch_core_media_negotiate_sdp(session, answer, &proceed, sdp_type) != 1 ||
		!(read_codec = switch_core_session_get_read_codec(session)) || !switch_core_codec_ready(read_codec) || !read_codec->implementation) {
		return -1;
	}
	return strstr(read_codec->implementation->fmtp, "octet-align=1") ? 1 : 0;
}

/* the payload type of our last SDP whose a=fmtp states want, -1 if none */
static int amrwb_local_pt(switch_core_session_t *session, const char *want)
{
	const char *sdp, *p;

	if (!(sdp = switch_channel_get_variable(switch_core_session_get_channel(session), "rtp_local_sdp_str"))) {
		return -1;
	}
	for (p = sdp; (p = strstr(p, "a=fmtp:")); p++) {
		if (strstr(p, want) && strstr(p, want) < strstr(p, "\r\n")) {
			return atoi(p + strlen("a=fmtp:"));
		}
	}
	return -1;
}

/* our offer, then the far end's answer on our payload type of that framing (answer_fmtp: its fmtp, NULL none);
 * the octet-align the read codec runs, -1 if negotiation failed */
static int amrwb_answer_framing(switch_core_session_t *session, switch_bool_t pick_oa, const char *answer_fmtp)
{
	int pt;

	if (amrwb_session_media(session, NULL) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	switch_core_media_gen_local_sdp(session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
	if ((pt = amrwb_local_pt(session, pick_oa ? "octet-align=1" : "octet-align=0")) < 0) {
		return -1;
	}
	return amrwb_answer_on(session, pt, answer_fmtp, SDP_ANSWER);
}

/* a UDP socket on 127.0.0.1, its port in *port; -1 on failure */
static int amrwb_udp_sink(switch_port_t *port)
{
	struct sockaddr_in addr = { 0 };
	socklen_t addr_len = sizeof(addr);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0 || getsockname(fd, (struct sockaddr *) &addr, &addr_len) < 0) {
		if (fd >= 0) close(fd);
		return -1;
	}
	*port = ntohs(addr.sin_port);
	return fd;
}

/* the session sends AMR-WB (octet aligned, mode-set=0,1,2, mode-change-period=2) over RTP to 127.0.0.1:port;
 * its payload type, -1 on failure */
static int amrwb_rtp_to(switch_core_session_t *session, switch_port_t port)
{
	char answer[512];
	uint8_t proceed = 0;
	int pt;

	/* the test session's own L16 codecs would stay in front of the negotiated ones */
	switch_core_session_unset_read_codec(session);
	switch_core_session_unset_write_codec(session);
	switch_channel_set_variable(switch_core_session_get_channel(session), "rtp_timer_name", "soft");
	if (amrwb_session_media(session, NULL) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	switch_core_media_gen_local_sdp(session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
	if ((pt = amrwb_local_pt(session, "octet-align=1")) < 0) {
		return -1;
	}
	switch_snprintf(answer, sizeof(answer),
		"v=0\r\no=- 2 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\nm=audio %d RTP/AVP %d\r\nc=IN IP4 127.0.0.1\r\n"
		"a=rtpmap:%d AMR-WB/16000\r\na=fmtp:%d octet-align=1;mode-set=0,1,2;mode-change-period=2\r\na=sendrecv\r\n",
		port, pt, pt, pt);
	if (switch_core_media_negotiate_sdp(session, answer, &proceed, SDP_ANSWER) != 1 ||
		switch_core_media_choose_ports(session, SWITCH_TRUE, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS ||
		switch_core_media_activate_rtp(session) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	return pt;
}

/* the null endpoint's write_frame, replaced by one that sends over RTP as mod_sofia does */
static switch_io_write_frame_t amrwb_null_write;

static switch_status_t amrwb_media_write(switch_core_session_t *session, switch_frame_t *frame, switch_io_flag_t flags, int stream_id)
{
	return switch_core_media_write_frame(session, frame, flags, stream_id, SWITCH_MEDIA_TYPE_AUDIO);
}

/* on: the session's frames go out over RTP; off: back to the null endpoint's write */
static switch_status_t amrwb_rtp_writes(switch_bool_t on)
{
	switch_endpoint_interface_t *endpoint = switch_loadable_module_get_endpoint_interface("null");

	if (!endpoint) {
		return SWITCH_STATUS_FALSE;
	}
	if (on && endpoint->io_routines->write_frame != amrwb_media_write) {
		amrwb_null_write = endpoint->io_routines->write_frame;
		endpoint->io_routines->write_frame = amrwb_media_write;
	} else if (!on && endpoint->io_routines->write_frame == amrwb_media_write) {
		endpoint->io_routines->write_frame = amrwb_null_write;
	}
	UNPROTECT_INTERFACE(endpoint);
	return SWITCH_STATUS_SUCCESS;
}

/* the frame type and RTP timestamp of the next packet that arrives at fd within wait_ms, -1 if none */
static int amrwb_rtp_recv(int fd, int wait_ms, uint32_t *ts)
{
	uint8_t packet[256];
	struct pollfd pfd = { 0 };
	ssize_t n;

	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, wait_ms) <= 0 || (n = recv(fd, packet, sizeof(packet), 0)) < 14 || (packet[0] & 0x1f)) {
		return -1;
	}
	*ts = ((uint32_t) packet[4] << 24) | ((uint32_t) packet[5] << 16) | ((uint32_t) packet[6] << 8) | packet[7];
	return (packet[13] >> 3) & 0x0f;
}

/* writes ms of silence to the session as an application does, as frames of codec (L16) with RTP timestamp ts (0:
 * none) (the core encodes it with the write codec, with amrwb_rtp_writes on it goes out over RTP) */
static switch_status_t amrwb_session_write(switch_core_session_t *session, switch_codec_t *codec, int ms, uint32_t ts)
{
	int16_t pcm[16 * 120] = { 0 };
	switch_frame_t frame = { 0 };

	frame.codec = codec;
	frame.data = pcm;
	frame.datalen = frame.buflen = (uint32_t) (16 * ms * sizeof(int16_t));
	frame.samples = (uint32_t) (16 * ms);
	frame.rate = 16000;
	frame.channels = 1;
	frame.timestamp = ts;
	return switch_core_session_write_frame(session, &frame, SWITCH_IO_FLAG_NONE, 0);
}

/* writes 20 ms of silence to the session; the frame type and RTP timestamp of the packet that arrives at fd, -1 if
 * none */
static int amrwb_rtp_send(switch_core_session_t *session, int pt, int fd, uint32_t *ts)
{
	switch_codec_t l16 = { 0 };
	switch_status_t status;

	if (switch_core_codec_init(&l16, "L16", NULL, NULL, 16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL,
							   switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	status = amrwb_session_write(session, &l16, 20, 0);
	switch_core_codec_destroy(&l16);
	if (status != SWITCH_STATUS_SUCCESS) {
		return -1;
	}
	return amrwb_rtp_recv(fd, 1000, ts);
}

static switch_frame_t amrwb_stub_frame;
static int amrwb_stub_reads = 0;
static uint32_t amrwb_stub_ts = 0;

/* each packet right after the previous one */
static switch_status_t amrwb_stub_read(switch_core_session_t *session, switch_frame_t **frame, switch_io_flag_t flags, int stream_id)
{
	amrwb_stub_reads++;
	amrwb_stub_frame.timestamp = amrwb_stub_ts;
	amrwb_stub_ts += amrwb_stub_frame.samples;
	*frame = &amrwb_stub_frame;
	return SWITCH_STATUS_SUCCESS;
}

static const char *amrwb_passes_to(switch_codec_t *codec, switch_codec_t *other)
{
	switch_codec_control_type_t rtype = SCCT_NONE;
	void *ret = NULL;

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "passes_to", SCCT_NONE, other, &rtype, &ret);
	return rtype == SCCT_STRING ? (const char *) ret : NULL;
}

static const char *amrwb_transcodes_dtx_to(switch_codec_t *codec, switch_codec_t *other)
{
	switch_codec_control_type_t rtype = SCCT_NONE;
	void *ret = NULL;

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "transcodes_dtx_to", SCCT_NONE, other, &rtype, &ret);
	return rtype == SCCT_STRING ? (const char *) ret : NULL;
}

static switch_io_write_frame_t amrwb_null_write = NULL;
static unsigned char amrwb_written[SWITCH_RECOMMENDED_BUFFER_SIZE];
static uint32_t amrwb_written_len = 0;
/* frames per payload amrwb_forwarded_ft() writes, and the writes the session made */
static int amrwb_payload_frames = 1, amrwb_writes = 0;

static switch_status_t amrwb_capture_write(switch_core_session_t *session, switch_frame_t *frame, switch_io_flag_t flags, int stream_id)
{
	amrwb_writes++;
	amrwb_written_len = frame->datalen <= sizeof(amrwb_written) ? frame->datalen : 0;
	memcpy(amrwb_written, frame->data, amrwb_written_len);
	return SWITCH_STATUS_SUCCESS;
}

/* writes a mode 8 payload of a leg answered mode-set=8 to the session, its write codec on to_fmtp (octet aligned);
 * the FT sent, -1 if nothing was; same: sent unchanged */
static int amrwb_forwarded_ft(switch_core_session_t *session, switch_memory_pool_t *pool, const char *to_fmtp, switch_bool_t *same)
{
	switch_endpoint_interface_t *endpoint = switch_loadable_module_get_endpoint_interface("null");
	switch_codec_t encoder = { 0 }, from = { 0 }, to = { 0 };
	unsigned char payload[SWITCH_RECOMMENDED_BUFFER_SIZE], frames[12][64];
	uint32_t len = sizeof(payload), rate = 16000;
	unsigned int flag = 0;
	switch_frame_t frame = { 0 };
	int16_t pcm[320];
	int ft = -1, i, f;

	*same = SWITCH_FALSE;
	amrwb_written_len = 0;
	amrwb_writes = 0;
	for (i = 0; i < 320; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000.0));
	if (endpoint && amrwb_init(&encoder, "octet-align=1; mode-set=8", SWITCH_CODEC_FLAG_ENCODE, pool) == SWITCH_STATUS_SUCCESS &&
		amrwb_init(&from, "octet-align=1; mode-set=8", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, pool) == SWITCH_STATUS_SUCCESS &&
		amrwb_init(&to, to_fmtp, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, switch_core_session_get_pool(session)) == SWITCH_STATUS_SUCCESS &&
		switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, payload, &len, &rate, &flag) == SWITCH_STATUS_SUCCESS &&
		switch_core_session_set_write_codec(session, &to) == SWITCH_STATUS_SUCCESS) {
		if (amrwb_payload_frames > 1) {
			memcpy(frames[0], payload, len);
			for (f = 1; f < amrwb_payload_frames; f++) {
				len = sizeof(frames[f]);
				switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &len, &rate, &flag);
			}
			len = amrwb_payload(frames, amrwb_payload_frames, SWITCH_TRUE, payload, sizeof(payload));
		}
		frame.codec = &from;
		frame.data = payload;
		frame.datalen = len;
		frame.buflen = sizeof(payload);
		frame.samples = 320 * amrwb_payload_frames;
		frame.rate = 16000;
		frame.channels = 1;
		amrwb_null_write = endpoint->io_routines->write_frame;
		endpoint->io_routines->write_frame = amrwb_capture_write;
		switch_core_session_write_frame(session, &frame, SWITCH_IO_FLAG_NONE, 0);
		endpoint->io_routines->write_frame = amrwb_null_write;
		switch_core_session_set_write_codec(session, NULL);
		if (amrwb_written_len > 1) {
			ft = (amrwb_written[1] >> 3) & 0x0f;
			*same = amrwb_written_len == frame.datalen && !memcmp(amrwb_written, payload, frame.datalen);
		}
	}
	if (switch_core_codec_ready(&to)) switch_core_codec_destroy(&to);
	if (switch_core_codec_ready(&from)) switch_core_codec_destroy(&from);
	if (switch_core_codec_ready(&encoder)) switch_core_codec_destroy(&encoder);
	if (endpoint) UNPROTECT_INTERFACE(endpoint);
	return ft;
}

FST_CORE_BEGIN(".")
{
	FST_SUITE_BEGIN(test_amrwb)
	{
		FST_SETUP_BEGIN()
		{
			fst_requires_module("mod_loopback");
			fst_requires_module("mod_amrwb");
		}
		FST_SETUP_END()

		FST_TEARDOWN_BEGIN()
		{
			switch_stream_handle_t stream = { 0 };

			/* a test that failed while debugging left it on */
			SWITCH_STANDARD_STREAM(stream);
			switch_api_execute("amrwb_debug", "off", NULL, &stream);
			switch_safe_free(stream.data);
			if (amrwb_conf_changed) {
				fst_check(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
			}
		}
		FST_TEARDOWN_END()

		FST_TEST_BEGIN(amrwb_decode) 
		{
			switch_codec_t read_codec = { 0 };
			switch_status_t status;
			switch_codec_settings_t codec_settings = {{ 0 }};
			uint32_t flags = 0;
			uint32_t rate = 16000;
			/*amrwb frame types*/
			static char no_data[] = "\x77\xc0";
			static char speech_lost[] = "\x77\x00";
			static char fail[] = "\x76\xc0";
			/*decode*/
			uint32_t decoded_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
			unsigned char decbuf[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			switch_stream_handle_t stream = { 0 };

			status = switch_core_codec_init(&read_codec,
			"AMR-WB",
			"mod_amrwb",
			"octet-align=0",
			16000,
			20,
			1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
			&codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			SWITCH_STANDARD_STREAM(stream);

			switch_api_execute("amrwb_debug", "on", NULL, &stream);

			switch_safe_free(stream.data);

			/* valid frame types are decoded, not concealed (no WARNING) */
			fst_requires(amrwb_log_watch_start());

			/*NO DATA = 0xf*/
			status = switch_core_codec_decode(&read_codec, NULL, &no_data, 2, 16000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(decoded_len, 640);

			/*SPEECH LOST = 0xe*/
			decoded_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
			status = switch_core_codec_decode(&read_codec, NULL, &speech_lost, 2, 16000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(decoded_len, 640);

			fst_check(amrwb_log_watch_stop());
			fst_check_int_equals(amrwb_warning_lines, 0);

			/*Invalid frame type*/
			fst_check(amrwb_log_watch_start());
			decoded_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
			status = switch_core_codec_decode(&read_codec, NULL, &fail, 2, 16000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(decoded_len, 640);
			fst_check(amrwb_log_watch_stop());
			fst_check_int_equals(amrwb_warning_lines, 1);
			fst_check(amrwb_decodes_as_lost("octet-align=0", (unsigned char *) fail, 2, fst_pool));

			switch_core_codec_destroy(&read_codec);

			SWITCH_STANDARD_STREAM(stream);
			switch_api_execute("amrwb_debug", "off", NULL, &stream);
			switch_safe_free(stream.data);
		}

		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_sid_transcode)
		{
			switch_codec_t source_be = { 0 };
			switch_codec_t source_oa = { 0 };
			switch_codec_t target_be = { 0 };
			switch_codec_t target_oa = { 0 };
			switch_codec_settings_t codec_settings = {{ 0 }};
			switch_status_t status;
			uint32_t flags = 0;
			uint32_t rate = 16000;
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			unsigned char speech_oa[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len = sizeof(decoded);
			uint32_t encoded_len = sizeof(encoded);
			uint32_t speech_oa_len;
			static unsigned char sid_be[] = "\xf4\xf8\xf7\xcf\x78\x00\x80";
			static unsigned char sid_oa[] = "\xf0\x4c\xe3\xdf\x3d\xe0\x02";

			status = switch_core_codec_init(&source_be,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=0",
				16000, 20, 1, SWITCH_CODEC_FLAG_DECODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			status = switch_core_codec_init(&source_oa,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=1",
				16000, 20, 1, SWITCH_CODEC_FLAG_DECODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			status = switch_core_codec_init(&target_be,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=0",
				16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			status = switch_core_codec_init(&target_oa,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=1",
				16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			decoded_len = sizeof(decoded);
			status = switch_core_codec_decode(&source_be, NULL, sid_be, sizeof(sid_be) - 1,
				16000, decoded, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			memset(encoded, 0, sizeof(encoded));
			encoded_len = sizeof(encoded);
			status = switch_core_codec_encode(&target_oa, &source_be, decoded, decoded_len,
				16000, encoded, &encoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(encoded_len == sizeof(sid_oa) - 1);
			fst_check(!memcmp(encoded, sid_oa, sizeof(sid_oa) - 1));

			decoded[0] ^= 1;
			memset(encoded, 0, sizeof(encoded));
			encoded_len = sizeof(encoded);
			status = switch_core_codec_encode(&target_oa, &source_be, decoded, decoded_len,
				16000, encoded, &encoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check((encoded[1] >> 3 & 0x0f) != 9);
			decoded[0] ^= 1;
			memset(encoded, 0, sizeof(encoded));
			encoded_len = sizeof(encoded);
			status = switch_core_codec_encode(&target_be, &source_be, decoded, decoded_len,
				16000, encoded, &encoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(encoded_len == sizeof(sid_be) - 1);
			fst_check(!memcmp(encoded, sid_be, sizeof(sid_be) - 1));

			decoded_len = sizeof(decoded);
			status = switch_core_codec_decode(&source_oa, NULL, sid_oa, sizeof(sid_oa) - 1,
				16000, decoded, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			memset(encoded, 0, sizeof(encoded));
			encoded_len = sizeof(encoded);
			status = switch_core_codec_encode(&target_be, &source_oa, decoded, decoded_len,
				16000, encoded, &encoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(encoded_len == sizeof(sid_be) - 1);
			fst_check(!memcmp(encoded, sid_be, sizeof(sid_be) - 1));

			speech_oa_len = sizeof(speech_oa);
			status = switch_core_codec_encode(&target_oa, NULL, decoded, decoded_len,
				16000, speech_oa, &speech_oa_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check((speech_oa[1] >> 3 & 0x0f) != 9);

			decoded_len = sizeof(decoded);
			status = switch_core_codec_decode(&source_oa, NULL, speech_oa, speech_oa_len,
				16000, decoded, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			memset(encoded, 0, sizeof(encoded));
			encoded_len = sizeof(encoded);
			status = switch_core_codec_encode(&target_be, &source_oa, decoded, decoded_len,
				16000, encoded, &encoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(encoded_len != sizeof(sid_be) - 1 || memcmp(encoded, sid_be, sizeof(sid_be) - 1));

			switch_core_codec_destroy(&target_oa);
			switch_core_codec_destroy(&target_be);
			switch_core_codec_destroy(&source_oa);
			switch_core_codec_destroy(&source_be);
		}

		FST_TEST_END()

		/* frames of one payload decode as the same frames in a payload each */
		FST_TEST_BEGIN(amrwb_decodes_multiple_frames)
		{
			int oa;

			for (oa = 0; oa < 2; oa++) {
				const char *fmtp = oa ? "mode-set=0,1,2;octet-align=1" : "mode-set=0,1,2;octet-align=0";
				switch_codec_t encoder = { 0 }, multi = { 0 }, single = { 0 };
				unsigned char frames[3][64], payload[512];
				unsigned char out_multi[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 }, out_single[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
				int16_t pcm[320];
				uint32_t len, out_len, single_len = 0, rate = 16000;
				unsigned int flag = 0;
				int f, i;

				fst_requires(amrwb_init(&encoder, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				for (f = 0; f < 3; f++) {
					for (i = 0; i < 320; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * (f * 320 + i) / 16000.0));
					len = sizeof(frames[f]);
					fst_check(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				}
				switch_core_codec_destroy(&encoder);
				/* a NO_DATA frame between speech frames */
				frames[1][1] = (15 << 3) | 0x04;

				fst_check(amrwb_init(&multi, fmtp, SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_check(amrwb_init(&single, fmtp, SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);

				len = amrwb_payload(frames, 3, oa, payload, sizeof(payload));
				out_len = sizeof(out_multi);
				fst_check(switch_core_codec_decode(&multi, NULL, payload, len, 16000, out_multi, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, 3 * 640);

				for (f = 0; f < 3; f++) {
					uint32_t one = 640;

					len = amrwb_payload(&frames[f], 1, oa, payload, sizeof(payload));
					fst_check(switch_core_codec_decode(&single, NULL, payload, len, 16000, out_single + single_len, &one, &rate, &flag) == SWITCH_STATUS_SUCCESS);
					single_len += one;
				}
				fst_check_int_equals(single_len, 3 * 640);
				fst_check(!memcmp(out_multi, out_single, 3 * 640));
				fst_check(amrwb_nonzero(out_multi, 640) && amrwb_nonzero(out_multi + 1280, 640));

				/* no room for the frames: concealed */
				len = amrwb_payload(frames, 3, oa, payload, sizeof(payload));
				out_len = 2 * 640;
				fst_check(switch_core_codec_decode(&multi, NULL, payload, len, 16000, out_multi, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, 640);

				switch_core_codec_destroy(&single);
				switch_core_codec_destroy(&multi);
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_decodes_two_sid_frames)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char two_sid_oa[] = { 0xf0, 0xcc, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_core_codec_decode(&codec, NULL, (void *) two_sid_oa, sizeof(two_sid_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 1280);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* after a SID, an empty slot is filled with the comfort noise the SID describes, at its level, for as long as
		 * the far end stays in DTX (a SID update every 8th frame) */
		FST_TEST_BEGIN(amrwb_empty_slot_after_sid_continues_comfort_noise)
		{
			switch_codec_t codec = { 0 };
			static unsigned char sid_be[] = "\xf4\xf8\xf7\xcf\x78\x00\x80";
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			double sid_rms, rms;
			int slot;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&codec, NULL, sid_be, sizeof(sid_be) - 1, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(out_len == 640);
			sid_rms = amrwb_rms(out, out_len);
			fst_requires(sid_rms > 0);
			fst_check(amrwb_in_dtx(&codec));

			for (slot = 1; slot < 8 * 4; slot++) {
				if (slot % 8 == 0) {
					out_len = sizeof(out);
					flag = 0;
					fst_requires(switch_core_codec_decode(&codec, NULL, sid_be, sizeof(sid_be) - 1, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
					continue;
				}
				fst_check(amrwb_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, 640);
				rms = amrwb_rms(out, out_len);
				fst_xcheck(rms > sid_rms / 4 && rms < sid_rms * 4, "comfort noise at the level of the SID");
			}
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* no SID since the last speech frame (or none at all): an empty slot is a gap, not DTX, and is not filled */
		FST_TEST_BEGIN(amrwb_empty_slot_without_sid_is_not_filled)
		{
			switch_codec_t codec = { 0 }, encoder = { 0 };
			static unsigned char sid_be[] = "\xf4\xf8\xf7\xcf\x78\x00\x80";
			int16_t pcm[320];
			unsigned char speech[SWITCH_RECOMMENDED_BUFFER_SIZE], out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t speech_len = sizeof(speech), out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int i;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&encoder, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);

			fst_check(!amrwb_in_dtx(&codec));
			fst_check(amrwb_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_BREAK);
			fst_check_int_equals(out_len, 0);

			for (i = 0; i < 320; i++) {
				pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000));
			}
			fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, speech, &speech_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);

			/* SID, then speech: the speech ends DTX */
			fst_requires(switch_core_codec_decode(&codec, NULL, sid_be, sizeof(sid_be) - 1, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, speech, speech_len, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check(!amrwb_in_dtx(&codec));
			fst_check(amrwb_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_BREAK);
			fst_check_int_equals(out_len, 0);

			switch_core_codec_destroy(&codec);
			switch_core_codec_destroy(&encoder);
		}
		FST_TEST_END()

		/* a damaged speech frame (Q=0) after a SID is decoded as a lost one, which keeps the decoder in DTX:
		 * the next empty slot is still filled with the comfort noise of the SID */
		FST_TEST_BEGIN(amrwb_q0_speech_after_sid_keeps_dtx)
		{
			switch_codec_t codec = { 0 }, encoder = { 0 };
			static unsigned char sid_be[] = "\xf4\xf8\xf7\xcf\x78\x00\x80";
			int16_t pcm[320];
			unsigned char speech[SWITCH_RECOMMENDED_BUFFER_SIZE], out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t speech_len = sizeof(speech), out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			double sid_rms, rms;
			int i;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&encoder, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);

			for (i = 0; i < 320; i++) {
				pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000));
			}
			fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, speech, &speech_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			/* bandwidth-efficient: CMR(4) F(1) FT(4) Q(1), so Q is bit 6 of the second byte */
			fst_requires(speech_len > 2);
			fst_requires((((speech[0] & 0x07) << 1) | (speech[1] >> 7)) < 9);
			fst_requires(speech[1] & 0x40);
			speech[1] &= ~0x40;

			fst_requires(switch_core_codec_decode(&codec, NULL, sid_be, sizeof(sid_be) - 1, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			sid_rms = amrwb_rms(out, out_len);
			fst_requires(sid_rms > 0);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, speech, speech_len, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_in_dtx(&codec));

			fst_check(amrwb_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 640);
			rms = amrwb_rms(out, out_len);
			fst_xcheck(rms > sid_rms / 4 && rms < sid_rms * 4, "comfort noise at the level of the SID");

			switch_core_codec_destroy(&codec);
			switch_core_codec_destroy(&encoder);
		}
		FST_TEST_END()

		/* a payload that is not a whole SID is not cached for relay: the encoder fed with its
		 * decoded PCM sends its own frame */
		FST_TEST_BEGIN(amrwb_truncated_sid_not_relayed)
		{
			static const unsigned char sid_be[] = { 0xf4, 0xf8, 0xf7, 0xcf, 0x78, 0x00, 0x80 };
			static const unsigned char sid_oa[] = { 0xf0, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			static const unsigned char short_payload[] = { 0xf0 };
			static const unsigned char reserved_oa[] = { 0xf0, 0x54 };
			static const unsigned char reserved_be_ft10[] = { 0xf5, 0x40 };
			const struct { const char *fmtp; const unsigned char *payload; uint32_t len; int sid; } cases[] = {
				{ "mode-set=0,1,2;octet-align=0", sid_be, sizeof(sid_be), 1 },
				{ "mode-set=0,1,2;octet-align=0", sid_be, sizeof(sid_be) - 1, 0 },
				{ "mode-set=0,1,2;octet-align=0", short_payload, sizeof(short_payload), 0 },
				{ "mode-set=0,1,2;octet-align=0", reserved_be_ft10, sizeof(reserved_be_ft10), 0 },
				{ "mode-set=0,1,2;octet-align=1", sid_oa, sizeof(sid_oa), 1 },
				{ "mode-set=0,1,2;octet-align=1", sid_oa, sizeof(sid_oa) - 1, 0 },
				{ "mode-set=0,1,2;octet-align=1", short_payload, sizeof(short_payload), 0 },
				{ "mode-set=0,1,2;octet-align=1", reserved_oa, sizeof(reserved_oa), 0 }
			};
			int i;

			for (i = 0; i < (int) (sizeof(cases) / sizeof(cases[0])); i++) {
				switch_codec_t source = { 0 }, target_oa = { 0 };
				unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 }, encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
				uint32_t decoded_len = sizeof(decoded), encoded_len = sizeof(encoded), rate = 16000;
				unsigned int flag = 0;

				if (amrwb_init(&source, cases[i].fmtp, SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS &&
					amrwb_init(&target_oa, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS &&
					switch_core_codec_decode(&source, NULL, (void *) cases[i].payload, cases[i].len, 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS &&
					switch_core_codec_encode(&target_oa, &source, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS) {
					fst_check_int_equals(((encoded[1] >> 3) & 0x0f) == 9, cases[i].sid);
				} else {
					fst_check(!"relay setup");
				}
				switch_core_codec_destroy(&target_oa);
				switch_core_codec_destroy(&source);
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_sid_advances_encoder_state)
		{
			switch_codec_t source_be = { 0 };
			switch_codec_t target_relay = { 0 };
			switch_codec_t target_control = { 0 };
			switch_codec_settings_t codec_settings = {{ 0 }};
			switch_status_t status;
			uint32_t flags = 0;
			uint32_t rate = 16000;
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			unsigned char relayed[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			unsigned char control[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len = sizeof(decoded);
			uint32_t relayed_len;
			uint32_t control_len;
			static unsigned char sid_be[] = "\xf4\xf8\xf7\xcf\x78\x00\x80";

			status = switch_core_codec_init(&source_be,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=0",
				16000, 20, 1, SWITCH_CODEC_FLAG_DECODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			status = switch_core_codec_init(&target_relay,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=1",
				16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			status = switch_core_codec_init(&target_control,
				"AMR-WB", "mod_amrwb", "mode-set=0,1,2;octet-align=1",
				16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE, &codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			status = switch_core_codec_decode(&source_be, NULL, sid_be, sizeof(sid_be) - 1,
				16000, decoded, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			relayed_len = sizeof(relayed);
			status = switch_core_codec_encode(&target_relay, &source_be, decoded, decoded_len,
				16000, relayed, &relayed_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check((relayed[1] >> 3 & 0x0f) == 9);
			control_len = sizeof(control);
			status = switch_core_codec_encode(&target_control, NULL, decoded, decoded_len,
				16000, control, &control_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			memset(decoded, 0, decoded_len);
			relayed_len = sizeof(relayed);
			control_len = sizeof(control);
			status = switch_core_codec_encode(&target_relay, NULL, decoded, decoded_len,
				16000, relayed, &relayed_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			status = switch_core_codec_encode(&target_control, NULL, decoded, decoded_len,
				16000, control, &control_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(relayed_len == control_len);
			fst_check(!memcmp(relayed, control, control_len));

			switch_core_codec_destroy(&target_control);
			switch_core_codec_destroy(&target_relay);
			switch_core_codec_destroy(&source_be);
		}

		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_mode_set_keeps_mode_8)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_init(&codec, "mode-set=2,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=2,8"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 8);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_mode_set_ignores_invalid_modes)
		{
			switch_codec_t codec = { 0 };

			/* no mode 0-8: no implementation matches */
			fst_check(amrwb_init(&codec, "mode-set=9,15;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) != SWITCH_STATUS_SUCCESS);
			memset(&codec, 0, sizeof(codec));

			fst_requires(amrwb_init(&codec, "mode-set=1,9;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=1;"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_answer_keeps_octet_align_with_fmtp_extra)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "octet-align=1"));
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "x-extra=1"));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_conceals_undecodable_payloads)
		{
			static const unsigned char short_payload[] = { 0xf0 };
			static const unsigned char reserved_be[] = { 0xf5, 0x40 };
			static const unsigned char reserved_oa[] = { 0xf0, 0x54 };
			/* second ToC: reserved FT 12 */
			static const unsigned char multi_be[] = { 0xfc, 0xf8, 0xf7, 0xcf, 0x78, 0x00, 0x80 };
			/* F set on every ToC: no last one */
			static const unsigned char unterminated_oa[] = { 0xf0, 0xcc, 0xcc, 0xcc };
			/* two SID ToCs, one SID */
			static const unsigned char short_multi_oa[] = { 0xf0, 0xcc, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			static const unsigned char truncated_sid_be[] = { 0xf4, 0xf8, 0xf7, 0xcf, 0x78, 0x00 };

			fst_check(amrwb_decodes_as_lost("octet-align=0", short_payload, sizeof(short_payload), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=0", reserved_be, sizeof(reserved_be), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=1", reserved_oa, sizeof(reserved_oa), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=0", multi_be, sizeof(multi_be), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=1", unterminated_oa, sizeof(unterminated_oa), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=1", short_multi_oa, sizeof(short_multi_oa), fst_pool));
			fst_check(amrwb_decodes_as_lost("octet-align=0", truncated_sid_be, sizeof(truncated_sid_be), fst_pool));
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_ignores_padding_after_the_frame)
		{
			const char *fmtps[] = { "mode-set=2;octet-align=1", "mode-set=2;octet-align=0", "mode-set=8;octet-align=1", "mode-set=8;octet-align=0" };
			int i;

			for (i = 0; i < 4; i++) {
				switch_codec_t encoder = { 0 };
				int16_t pcm[320];
				unsigned char frame[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
				uint32_t frame_len = sizeof(frame), rate = 16000;
				unsigned int flag = 0;
				int j;

				for (j = 0; j < 320; j++) pcm[j] = (int16_t) (8000 * sin(2 * M_PI * 440 * j / 16000.0));
				fst_requires(amrwb_init(&encoder, fmtps[i], SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frame, &frame_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				switch_core_codec_destroy(&encoder);

				fst_check(amrwb_decode_same(fmtps[i], frame, frame_len, frame, frame_len + 3, fst_pool));
				fst_check(!amrwb_decodes_as_lost(fmtps[i], frame, frame_len, fst_pool));
				fst_check(!amrwb_decodes_as_lost(fmtps[i], frame, frame_len + 3, fst_pool));
				fst_check(amrwb_decodes_as_lost(fmtps[i], frame, frame_len + 4, fst_pool));
				fst_check(amrwb_decodes_as_lost(fmtps[i], frame, frame_len - 1, fst_pool));

				/* RTP padding (RFC 3550 5.1): any length, count in the last byte */
				frame[frame_len + 7] = 7;
				fst_check(amrwb_decodes_as_lost(fmtps[i], frame, frame_len + 8, fst_pool));
				frame[frame_len + 7] = 8;
				fst_check(amrwb_decode_same(fmtps[i], frame, frame_len, frame, frame_len + 8, fst_pool));
				fst_check(!amrwb_decodes_as_lost(fmtps[i], frame, frame_len + 8, fst_pool));
				frame[frame_len + 7] = 0;
				frame[frame_len + 39] = 40;
				fst_check(amrwb_decode_same(fmtps[i], frame, frame_len, frame, frame_len + 40, fst_pool));
				frame[frame_len + 39] = 0;
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_conceals_octet_align_mismatch)
		{
			const char *fmtps[] = { "mode-set=2;octet-align=1", "mode-set=2;octet-align=0" };
			int i;

			for (i = 0; i < 2; i++) {
				switch_codec_t encoder = { 0 };
				int16_t pcm[320];
				unsigned char frame[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
				uint32_t frame_len = sizeof(frame), rate = 16000;
				unsigned int flag = 0;
				int j;

				for (j = 0; j < 320; j++) pcm[j] = (int16_t) (8000 * sin(2 * M_PI * 440 * j / 16000.0));
				fst_requires(amrwb_init(&encoder, fmtps[i], SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frame, &frame_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				switch_core_codec_destroy(&encoder);

				fst_check(amrwb_decodes_as_lost(fmtps[1 - i], frame, frame_len, fst_pool));
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_does_not_match_unsupported_payload_options)
		{
			switch_codec_interface_t *codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb");
			const switch_codec_implementation_t *impl;
			int matched = 0, unsupported_matched = 0;

			fst_requires(codec_interface);
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				if (!impl->matches_fmtp) {
					continue;
				}
				matched += impl->matches_fmtp("octet-align=1", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp("octet-align=1;crc=1", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp("octet-align=1;robust-sorting=1", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp("octet-align=1;interleaving=4", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp("octet-align=1;channels=2", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp(impl->fmtp, "octet-align=1;crc=1") == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp(impl->fmtp, "octet-align=1;interleaving=4") == SWITCH_STATUS_SUCCESS;
				/* a mode-set without a mode 0-8 */
				unsupported_matched += impl->matches_fmtp("octet-align=1;mode-set=9,15", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				unsupported_matched += impl->matches_fmtp("octet-align=1;mode-set=abc", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				matched += impl->matches_fmtp("octet-align=1;mode-set=0, 1 ,8,9", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				matched += impl->matches_fmtp("octet-align=1;mode-set=", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				matched += impl->matches_fmtp("octet-align=1;crc=0;robust-sorting=0", impl->fmtp) == SWITCH_STATUS_SUCCESS;
				/* interleaving present means interleaving (RFC 4867 8.1) */
				unsupported_matched += impl->matches_fmtp("octet-align=1;interleaving=0", impl->fmtp) == SWITCH_STATUS_SUCCESS;
			}
			UNPROTECT_INTERFACE(codec_interface);

			/* each accepted fmtp by the octet-aligned implementation */
			fst_check_int_equals(matched, 4);
			fst_check_int_equals(unsupported_matched, 0);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_negotiated_octet_align_wins_over_force)
		{
			const struct { const char *fmtp; uint32_t len; } cases[] = {
				{ "mode-set=2;octet-align=0", 33 },	/* stated: bandwidth-efficient despite force-oa */
				{ "mode-set=2;octet-align=1", 34 },
				{ "mode-set=2", 34 }			/* not stated: force-oa applies */
			};
			int i;

			for (i = 0; i < 3; i++) {
				switch_codec_t codec = { 0 };
				int16_t pcm[320] = { 0 };
				unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
				uint32_t encoded_len = sizeof(encoded), rate = 16000;
				unsigned int flag = 0;

				fst_requires(amrwb_init(&codec, cases[i].fmtp, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(encoded_len, cases[i].len);
				switch_core_codec_destroy(&codec);
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_octet_align_parsed_like_the_matcher)
		{
			switch_codec_t codec = { 0 };
			int16_t pcm[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=true", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 34);
			switch_core_codec_destroy(&codec);

			encoded_len = sizeof(encoded);
			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align= 1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 34);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_parses_long_fmtp)
		{
			switch_codec_t codec = { 0 };
			int16_t pcm[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "a=1;b=1;c=1;d=1;e=1;f=1;g=1;h=1;i=1;j=1;k=1;mode-set=2;octet-align=0",
									SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=2;"));
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 33);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* Q=0 (damaged frame): decoded as a lost frame */
		FST_TEST_BEGIN(amrwb_q0_frame_is_decoded_as_lost)
		{
			switch_codec_t encoder = { 0 }, damaged = { 0 }, lost = { 0 };
			static const unsigned char lost_oa[] = { 0xf0, 0x74 };
			int16_t pcm[320];
			unsigned char frames[10][64];
			uint32_t frame_len[10];
			unsigned char out_damaged[SWITCH_RECOMMENDED_BUFFER_SIZE], out_lost[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t len_damaged = 0, len_lost = 0, rate = 16000;
			unsigned int flag = 0;
			int f, i, differ = 0;

			fst_requires(amrwb_init(&encoder, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&damaged, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&lost, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);

			for (f = 0; f < 10; f++) {
				for (i = 0; i < 320; i++) {
					pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * (f * 320 + i) / 16000.0));
				}
				frame_len[f] = sizeof(frames[f]);
				if (switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &frame_len[f], &rate, &flag) != SWITCH_STATUS_SUCCESS) break;
			}
			fst_requires(f == 10);
			frames[5][1] &= ~0x04;

			/* same history, then the Q=0 frame vs a lost frame, then the same good frames */
			for (f = 0; f < 10; f++) {
				len_damaged = sizeof(out_damaged);
				fst_requires(switch_core_codec_decode(&damaged, NULL, frames[f], frame_len[f], 16000, out_damaged, &len_damaged, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				len_lost = sizeof(out_lost);
				if (f != 5) {
					fst_requires(switch_core_codec_decode(&lost, NULL, frames[f], frame_len[f], 16000, out_lost, &len_lost, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				} else {
					fst_requires(switch_core_codec_decode(&lost, NULL, (void *) lost_oa, sizeof(lost_oa), 16000, out_lost, &len_lost, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				}
				differ += f >= 5 && (len_damaged != len_lost || memcmp(out_damaged, out_lost, len_lost));
			}

			fst_check_int_equals(differ, 0);

			switch_core_codec_destroy(&lost);
			switch_core_codec_destroy(&damaged);
			switch_core_codec_destroy(&encoder);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_bitrate_adjustment_stays_in_mode_set)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			amrwb_adjust(&codec, "increase");
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			amrwb_adjust(&codec, "increase");
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			amrwb_adjust(&codec, "default");
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			amrwb_adjust(&codec, "minimum");
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_adjust(&codec, "minimum");
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_encoder_follows_received_cmr)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr1_oa[] = { 0x10, 0x7c };
			static const unsigned char cmr15_oa[] = { 0xf0, 0x7c };
			static const unsigned char cmr8_oa[] = { 0x80, 0x7c };
			static const unsigned char cmr9_oa[] = { 0x90, 0x7c };
			static const unsigned char cmr12_oa[] = { 0xc0, 0x7c };
			static const unsigned char cmr5_oa[] = { 0x50, 0x7c };
			static const unsigned char cmr2_oa[] = { 0x20, 0x7c };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);

			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);

			/* outside the mode-set: ignored, the previous request stays (RFC 4867 4.3.1) */
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr8_oa, sizeof(cmr8_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);

			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);

			/* reserved CMR 9-14: ignored, the previous request stays */
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr9_oa, sizeof(cmr9_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr12_oa, sizeof(cmr12_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);

			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr15_oa, sizeof(cmr15_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);

			/* non-contiguous mode-set: requests between its modes are ignored */
			fst_requires(amrwb_init(&codec, "mode-set=0,2,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr5_oa, sizeof(cmr5_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 8);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr2_oa, sizeof(cmr2_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_encoder_steps_to_received_cmr)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			static const unsigned char cmr15_oa[] = { 0xf0, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int ft;

			/* neighbor, every 2nd frame */
			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-neighbor=1;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 1);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 1);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr15_oa, sizeof(cmr15_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 1);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 1);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			switch_core_codec_destroy(&codec);

			/* neighbor within a non-contiguous mode-set */
			fst_requires(amrwb_init(&codec, "mode-set=0,2,8;mode-change-neighbor=1;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 8);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			switch_core_codec_destroy(&codec);

			/* period only: changes at even frames */
			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr15_oa, sizeof(cmr15_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* mode-change-period: blocks as the sent RTP timestamps count them; no change on a frame sent after a pause
		 * until its timestamp is known */
		FST_TEST_BEGIN(amrwb_mode_change_period_follows_the_sent_timestamps)
		{
			switch_codec_t codec = { 0 };
			unsigned char cmr0[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000, base = 0xfffffe00;
			unsigned int flag = 0;
			int pass, ft, block;

			/* 0: the timestamps jump over the pause (4 blocks, through the wrap); 1: contiguous (linear timestamps) */
			for (pass = 0; pass < 2; pass++) {
				fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				amrwb_check_int(amrwb_encode_sent(&codec, base), 2);
				out_len = sizeof(out);
				fst_requires(switch_core_codec_decode(&codec, NULL, cmr0, sizeof(cmr0), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				amrwb_check_int(amrwb_encode_sent(&codec, base + 320), 2);
				switch_sleep(80000);
				block = pass ? 2 : 5;
				amrwb_check_int(amrwb_encode_sent(&codec, base + block * 320), 2);
				for (block++, ft = 2; block < 10 && (ft = amrwb_encode_sent(&codec, base + block * 320)) == 2; block++);
				fst_check_int_equals(ft, 0);
				fst_check_int_equals(block % 2, 0);
				switch_core_codec_destroy(&codec);
			}
		}
		FST_TEST_END()

		/* encodes not reported yet (queued, or not sent over RTP at all) go on from the last block sent */
		FST_TEST_BEGIN(amrwb_mode_change_period_counts_unreported_encodes)
		{
			switch_codec_t codec = { 0 };
			unsigned char cmr0[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int ft = 2, i;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_int(amrwb_encode_sent(&codec, 0), 2);
			fst_requires(switch_core_codec_decode(&codec, NULL, cmr0, sizeof(cmr0), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			for (i = 0; i < 60 && (ft = amrwb_encoded_ft(&codec, SWITCH_TRUE)) == 2; i++);
			fst_check_int_equals(ft, 0);
			/* blocks 1 (odd) and 2 */
			fst_check_int_equals(i, 1);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* frames queued before they are sent (a 40 ms input to this 20 ms codec): each report places the oldest
		 * one, the ones queued after it keep their blocks */
		FST_TEST_BEGIN(amrwb_mode_change_period_with_queued_frames)
		{
			switch_codec_t codec = { 0 };
			unsigned char cmr0[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000, ts;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_int(amrwb_encode_sent(&codec, 0), 2);
			/* blocks 1 and 2 encoded, then sent */
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			ts = 320;
			switch_core_codec_control(&codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "sent", SCCT_INT, &ts, NULL, NULL);
			ts = 640;
			switch_core_codec_control(&codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "sent", SCCT_INT, &ts, NULL, NULL);
			fst_requires(switch_core_codec_decode(&codec, NULL, cmr0, sizeof(cmr0), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			/* blocks 3 and 4 encoded; block 3 sent before block 4 is encoded would not change it either */
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			ts = 960;
			switch_core_codec_control(&codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "sent", SCCT_INT, &ts, NULL, NULL);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* a frame not sent: the next one's block is not known (with linear timestamps it takes the block of the one
		 * not sent) until it is sent */
		FST_TEST_BEGIN(amrwb_mode_change_period_after_a_frame_not_sent)
		{
			switch_codec_t codec = { 0 };
			unsigned char cmr0[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_int(amrwb_encode_sent(&codec, 0), 2);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_control(&codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "unsent", SCCT_NONE, NULL, NULL, NULL);
			fst_requires(switch_core_codec_decode(&codec, NULL, cmr0, sizeof(cmr0), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			/* counted block 2, but not known: no change; sent as block 1 */
			amrwb_check_int(amrwb_encode_sent(&codec, 320), 2);
			amrwb_check_int(amrwb_encode_sent(&codec, 640), 0);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* a received mode request reaches the encoder also when the core returns the payload undecoded */
		FST_TEST_BEGIN(amrwb_cmr_reaches_the_encoder_without_a_decode)
		{
			switch_codec_t writer = { 0 }, reader = { 0 };
			switch_core_session_t *session;
			switch_endpoint_interface_t *endpoint;
			switch_io_read_frame_t null_read;
			unsigned char cmr0[2] = { 0x00, 0x7c };
			/* CMR 0, then 5 bytes that are neither frames nor RTP padding */
			unsigned char bad[7] = { 0x00, 0x7c, 1, 2, 3, 4, 9 };
			switch_frame_t *read = NULL;
			int ft;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			fst_requires((endpoint = switch_loadable_module_get_endpoint_interface("null")));
			memset(&amrwb_stub_frame, 0, sizeof(amrwb_stub_frame));
			amrwb_stub_frame.codec = &reader;
			amrwb_stub_frame.data = cmr0;
			amrwb_stub_frame.datalen = sizeof(cmr0);
			amrwb_stub_frame.buflen = sizeof(cmr0);
			amrwb_stub_frame.samples = 320;
			amrwb_stub_frame.rate = 16000;
			amrwb_stub_frame.channels = 1;

			null_read = endpoint->io_routines->read_frame;
			endpoint->io_routines->read_frame = amrwb_stub_read;
			amrwb_stub_frame.data = bad;
			amrwb_stub_frame.datalen = sizeof(bad);
			switch_core_session_read_frame(session, &read, SWITCH_IO_FLAG_NONE, 0);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			amrwb_stub_frame.data = cmr0;
			amrwb_stub_frame.datalen = sizeof(cmr0);
			switch_core_session_read_frame(session, &read, SWITCH_IO_FLAG_NONE, 0);
			endpoint->io_routines->read_frame = null_read;
			UNPROTECT_INTERFACE(endpoint);

			/* a payload that does not unpack carries no request */
			fst_check_int_equals(ft, 2);
			/* returned as received: not decoded */
			fst_check(read == &amrwb_stub_frame);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			amrwb_cmr_session_end(session, &reader, &writer);
		}
		FST_TEST_END()

		/* through the core and RTP, with the soft timer's timestamps and with linear ones: every mode change on the
		 * wire is on an even frame-block, also after a pause */
		FST_SESSION_BEGIN_RATE(amrwb_mode_changes_on_the_wire_keep_the_period, 16000)
		{
			unsigned char cmr[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000, ts, first = 0;
			unsigned int flag = 0;
			switch_port_t port = 0;
			switch_rtp_t *rtp;
			int fd, pt, ft = -1, prev = -1, i, pass;

			fst_requires((fd = amrwb_udp_sink(&port)) >= 0);
			fst_requires((pt = amrwb_rtp_to(fst_session, port)) >= 0);
			fst_requires((rtp = switch_core_media_get_rtp_session(fst_session, SWITCH_MEDIA_TYPE_AUDIO)));
			fst_requires(amrwb_rtp_writes(SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
			for (pass = 0; pass < 2; pass++) {
				if (pass) {
					switch_rtp_intentional_bugs(rtp, RTP_BUG_SEND_LINEAR_TIMESTAMPS);
				}
				/* CMR 15 (back up to mode 2), then after 6 frames CMR 0 and a pause */
				for (i = 0; i < 16; i++) {
					if (i == 0 || i == 6) {
						cmr[0] = i ? 0x00 : 0xf0;
						out_len = sizeof(out);
						fst_requires(switch_core_codec_decode(switch_core_session_get_read_codec(fst_session), NULL, cmr, sizeof(cmr), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
					}
					if (i == 6) {
						switch_sleep(90000);
					}
					fst_requires((ft = amrwb_rtp_send(fst_session, pt, fd, &ts)) >= 0);
					if (prev < 0) {
						first = ts;
					} else if (ft != prev) {
						fst_xcheck((((ts - first) / 320) % 2) == 0, "mode change on an odd frame-block");
					}
					if (i == 5) {
						fst_check_int_equals(ft, 2);
					}
					prev = ft;
				}
				fst_check_int_equals(ft, 0);
			}
			amrwb_rtp_writes(SWITCH_FALSE);
			close(fd);
		}
		FST_SESSION_END()

		/* 40 ms input to the 20 ms write codec: the core encodes two frames at a time and its write thread sends them
		 * one per 20 ms; every mode change on the wire is still on an even frame-block */
		FST_SESSION_BEGIN_RATE(amrwb_mode_changes_on_the_wire_with_queued_frames, 16000)
		{
			unsigned char cmr[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000, ts, first = 0;
			unsigned int flag = 0;
			switch_port_t port = 0;
			switch_codec_t l16 = { 0 }, l16_20 = { 0 };
			switch_time_t start, until;
			int fd, ft, prev = -1, i, packets = 0, changes = 0, odd = 0;

			fst_requires((fd = amrwb_udp_sink(&port)) >= 0);
			fst_requires(amrwb_rtp_to(fst_session, port) >= 0);
			fst_requires(switch_core_codec_init(&l16, "L16", NULL, NULL, 16000, 40, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_init(&l16_20, "L16", NULL, NULL, 16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_rtp_writes(SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
			start = switch_micro_time_now();
			for (i = 0; i < 40; i++) {
				/* a new request every 6 inputs (240 ms): 0, then none (back up to mode 2), ... */
				if (i % 6 == 0) {
					cmr[0] = (i / 6) % 2 ? 0xf0 : 0x00;
					out_len = sizeof(out);
					switch_core_codec_decode(switch_core_session_get_read_codec(fst_session), NULL, cmr, sizeof(cmr), 16000, out, &out_len, &rate, &flag);
				}
				if (amrwb_session_write(fst_session, &l16, 40, 0) != SWITCH_STATUS_SUCCESS) {
					break;
				}
				/* once the write thread queues: one 20 ms frame more, an odd number of frames queued from then on */
				if (i == 3 && amrwb_session_write(fst_session, &l16_20, 20, 0) != SWITCH_STATUS_SUCCESS) {
					break;
				}
				for (until = start + (i + 1) * 40000; switch_micro_time_now() < until; ) {
					if ((ft = amrwb_rtp_recv(fd, (int) ((until - switch_micro_time_now()) / 1000) + 1, &ts)) < 0) {
						continue;
					}
					if (!packets++) {
						first = ts;
					} else if (ft != prev) {
						changes++;
						odd += (((ts - first) / 320) % 2) != 0;
					}
					prev = ft;
				}
			}
			amrwb_rtp_writes(SWITCH_FALSE);
			switch_core_codec_destroy(&l16);
			switch_core_codec_destroy(&l16_20);
			close(fd);

			fst_check_int_equals(i, 40);
			fst_check(packets >= 70);
			fst_check(changes >= 4);
			fst_xcheck(odd == 0, "mode change on an odd frame-block");
		}
		FST_SESSION_END()

		/* input with its own RTP timestamps: an input on time that skips a source block is placed by its timestamp
		 * when the core keeps it on the wire, and by the count with linear timestamps; every mode change still goes
		 * out on an even frame-block */
		FST_SESSION_BEGIN_RATE(amrwb_mode_change_on_the_wire_after_a_skipped_source_block, 16000)
		{
			unsigned char cmr[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000, src, ts, first = 0, last = 0;
			unsigned int flag = 0;
			switch_port_t port = 0;
			switch_codec_t l16 = { 0 };
			switch_rtp_t *rtp;
			int fd, ft = -1, prev = -1, i, pass;

			fst_requires((fd = amrwb_udp_sink(&port)) >= 0);
			fst_requires(amrwb_rtp_to(fst_session, port) >= 0);
			fst_requires((rtp = switch_core_media_get_rtp_session(fst_session, SWITCH_MEDIA_TYPE_AUDIO)));
			fst_requires(switch_core_codec_init(&l16, "L16", NULL, NULL, 16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_rtp_writes(SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
			for (pass = 0; pass < 2; pass++) {
				if (pass) {
					switch_rtp_intentional_bugs(rtp, RTP_BUG_SEND_LINEAR_TIMESTAMPS);
				}
				src = 16000 + (uint32_t) pass * 32000;
				/* CMR 15 (back up to mode 2), source blocks 0, 1, then CMR 0 and blocks 3, 4, ...; after the switch to
				 * linear timestamps one frame first, its report shows they are not kept */
				for (i = pass ? -1 : 0; i < 10; i++) {
					if (i == 0 || i == 2) {
						cmr[0] = i ? 0x00 : 0xf0;
						out_len = sizeof(out);
						switch_core_codec_decode(switch_core_session_get_read_codec(fst_session), NULL, cmr, sizeof(cmr), 16000, out, &out_len, &rate, &flag);
					}
					fst_requires(amrwb_session_write(fst_session, &l16, 20, src + (uint32_t) ((i < 2 ? i : i + 1) * 320)) == SWITCH_STATUS_SUCCESS);
					fst_requires((ft = amrwb_rtp_recv(fd, 1000, &ts)) >= 0);
					if (prev < 0) {
						first = ts;
					} else if (ft != prev) {
						fst_xcheck((((ts - first) / 320) % 2) == 0, "mode change on an odd frame-block");
					}
					if (i == 2) {
						/* the skipped block is on the wire too, or not with linear timestamps */
						fst_check_int_equals(ts - last, pass ? 320 : 640);
					}
					prev = ft;
					last = ts;
				}
				fst_check_int_equals(ft, 0);
			}
			amrwb_rtp_writes(SWITCH_FALSE);
			switch_core_codec_destroy(&l16);
			close(fd);
		}
		FST_SESSION_END()

		/* normalised timestamps: the input's are not kept, so an on-time input after a skipped source block (blocks 0,
		 * 1, 2, then CMR 0 and block 4, sent as wire block 3) is placed by the count */
		FST_SESSION_BEGIN_RATE(amrwb_mode_change_on_the_wire_with_normalised_timestamps, 16000)
		{
			unsigned char cmr0[2] = { 0x00, 0x7c }, out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000, ts, first = 0, last = 0;
			unsigned int flag = 0;
			switch_port_t port = 0;
			switch_codec_t l16 = { 0 };
			switch_rtp_t *rtp;
			int fd, ft = -1, prev = -1, i;

			fst_requires((fd = amrwb_udp_sink(&port)) >= 0);
			fst_requires(amrwb_rtp_to(fst_session, port) >= 0);
			fst_requires((rtp = switch_core_media_get_rtp_session(fst_session, SWITCH_MEDIA_TYPE_AUDIO)));
			switch_rtp_intentional_bugs(rtp, RTP_BUG_SEND_NORMALISED_TIMESTAMPS);
			fst_requires(switch_core_codec_init(&l16, "L16", NULL, NULL, 16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_rtp_writes(SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
			for (i = 0; i < 10; i++) {
				if (i == 3) {
					switch_core_codec_decode(switch_core_session_get_read_codec(fst_session), NULL, cmr0, sizeof(cmr0), 16000, out, &out_len, &rate, &flag);
				}
				fst_requires(amrwb_session_write(fst_session, &l16, 20, 16000 + (uint32_t) ((i < 3 ? i : i + 1) * 320)) == SWITCH_STATUS_SUCCESS);
				fst_requires((ft = amrwb_rtp_recv(fd, 1000, &ts)) >= 0);
				if (prev < 0) {
					first = ts;
				} else if (ft != prev) {
					fst_xcheck((((ts - first) / 320) % 2) == 0, "mode change on an odd frame-block");
				}
				if (i == 3) {
					/* the skipped block is not on the wire */
					fst_check_int_equals(ts - last, 320);
				}
				prev = ft;
				last = ts;
			}
			fst_check_int_equals(ft, 0);
			amrwb_rtp_writes(SWITCH_FALSE);
			switch_core_codec_destroy(&l16);
			close(fd);
		}
		FST_SESSION_END()

		FST_TEST_BEGIN(amrwb_only_the_read_codec_passes_cmr_to_the_write_codec)
		{
			switch_core_session_t *session = NULL;
			switch_call_cause_t cause;
			switch_codec_t writer = { 0 }, reader = { 0 }, other = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int ft;

			fst_requires(switch_ivr_originate(NULL, &session, &cause, "null/amrwb-cmr", 0, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_init(&writer, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_init(&reader, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_init(&other, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			switch_core_session_unset_read_codec(session);
			switch_core_session_unset_write_codec(session);
			fst_check(switch_core_session_set_write_codec(session, &writer) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_core_session_set_read_codec(session, &reader) == SWITCH_STATUS_SUCCESS);
			writer.session = reader.session = other.session = session;

			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&other, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);

			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&reader, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);

			switch_core_codec_destroy(&other);
			amrwb_cmr_session_end(session, &reader, &writer);
		}
		FST_TEST_END()

		/* the request ends with the read codec that received it (e.g. replaced on re-INVITE) */
		FST_TEST_BEGIN(amrwb_cmr_request_ends_with_the_read_codec)
		{
			switch_core_session_t *session;
			switch_codec_t writer = { 0 }, reader = { 0 }, reader2 = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int ft;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			fst_check(switch_core_codec_decode(&reader, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);

			switch_core_session_unset_read_codec(session);
			switch_core_codec_destroy(&reader);
			fst_check(amrwb_init(&reader2, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_core_session_set_read_codec(session, &reader2) == SWITCH_STATUS_SUCCESS);
			reader2.session = session;
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);

			amrwb_cmr_session_end(session, &reader2, &writer);
		}
		FST_TEST_END()

		/* decode on the session read codec while the session write codec encodes */
		FST_TEST_BEGIN(amrwb_cmr_handoff_with_concurrent_decode_and_encode)
		{
			switch_core_session_t *session;
			switch_codec_t writer = { 0 }, reader = { 0 };
			struct amrwb_cmr_feeder feeder = { 0 };
			switch_thread_t *thread = NULL;
			switch_threadattr_t *attr = NULL;
			switch_status_t retval;
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int i, ft;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			feeder.reader = &reader;
			feeder.frames = 3000;
			switch_threadattr_create(&attr, fst_pool);
			fst_check(switch_thread_create(&thread, attr, amrwb_cmr_feeder_run, &feeder, fst_pool) == SWITCH_STATUS_SUCCESS);
			for (i = 0; i < 1000; i++) {
				amrwb_encoded_ft(&writer, SWITCH_TRUE);
			}
			if (thread) {
				switch_thread_join(&retval, thread);
			}

			fst_check(switch_core_codec_decode(&reader, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);

			amrwb_cmr_session_end(session, &reader, &writer);
		}
		FST_TEST_END()

		/* re-INVITE: a new codec only when octet-align, the answered, encoded or signalled mode-set, or the mode-change
		 * parameters change */
		FST_TEST_BEGIN(amrwb_reports_fmtp_framing_changes)
		{
			switch_codec_t codec = { 0 };
			const char *r;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1");
			fst_check(r && !strcmp(r, "false"));
			r = amrwb_changes_framing(&codec, "octet-align=1; mode-set=2,1,0");
			fst_check(r && !strcmp(r, "false"));
			/* not stated: force-oa=1 in the test configuration */
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2");
			fst_check(r && !strcmp(r, "false"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=0");
			fst_check(r && !strcmp(r, "true"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1;octet-align=1");
			fst_check(r && !strcmp(r, "true"));
			/* no mode-set: we answer and encode the configured 0,1,2 as before, but the peer no longer signals one */
			r = amrwb_changes_framing(&codec, "octet-align=1");
			fst_check(r && !strcmp(r, "true"));
			/* period 1: no restriction, as before */
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1;mode-change-period=1");
			fst_check(r && !strcmp(r, "false"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1;mode-change-period=2");
			fst_check(r && !strcmp(r, "true"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1;mode-change-neighbor=1");
			fst_check(r && !strcmp(r, "true"));
			/* the answer would return crc=0 now */
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1;crc=0");
			fst_check(r && !strcmp(r, "true"));
			switch_core_codec_destroy(&codec);

			/* offer without mode-set, re-offer with the mode-set we answered: the peer now signals it, so CMRs
			 * outside it are ignored from then on */
			fst_requires(amrwb_init(&codec, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			r = amrwb_changes_framing(&codec, "octet-align=1");
			fst_check(r && !strcmp(r, "false"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;octet-align=1");
			fst_check(r && !strcmp(r, "true"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1;octet-align=1");
			fst_check(r && !strcmp(r, "true"));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* the debug log shows FT without the F bit */
		FST_TEST_BEGIN(amrwb_debug_log_shows_the_frame_type)
		{
			switch_codec_t codec = { 0 };
			switch_stream_handle_t stream = { 0 };
			static const unsigned char multi_oa[] = { 0xf0, 0xcc, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			SWITCH_STANDARD_STREAM(stream);
			switch_api_execute("amrwb_debug", "on", NULL, &stream);
			switch_safe_free(stream.data);
			fst_check(amrwb_log_watch_start());
			switch_core_codec_decode(&codec, NULL, (void *) multi_oa, sizeof(multi_oa), 16000, out, &out_len, &rate, &flag);
			fst_check(amrwb_log_watch_stop());
			SWITCH_STANDARD_STREAM(stream);
			switch_api_execute("amrwb_debug", "off", NULL, &stream);
			switch_safe_free(stream.data);
			switch_core_codec_destroy(&codec);

			fst_check_int_equals(amrwb_ft_ok_lines, 1);
			fst_check_int_equals(amrwb_ft_bad_lines, 0);
		}
		FST_TEST_END()

		/* a mode-change-period below 1 does not restrict mode changes */
		FST_TEST_BEGIN(amrwb_ignores_invalid_mode_change_period)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int ft;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;mode-change-period=-1;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 2);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			ft = amrwb_encoded_ft(&codec, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* spaces around "=" and after values in fmtp parameters */
		FST_TEST_BEGIN(amrwb_fmtp_keys_allow_spaces)
		{
			switch_codec_t codec = { 0 };
			switch_codec_interface_t *codec_interface;
			const switch_codec_implementation_t *impl;
			int16_t pcm[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;
			int wrong = 0;

			fst_requires(amrwb_init(&codec, "mode-set = 2; octet-align = 0", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=2;"));
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 33);
			switch_core_codec_destroy(&codec);

			encoded_len = sizeof(encoded);
			fst_requires(amrwb_init(&codec, "octet-align=1 ;mode-set=2 ", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=2;"));
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 34);
			switch_core_codec_destroy(&codec);

			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				switch_bool_t oa_impl = strstr(impl->fmtp, "octet-align=1") ? SWITCH_TRUE : SWITCH_FALSE;

				wrong += (impl->matches_fmtp("octet-align = 1", impl->fmtp) == SWITCH_STATUS_SUCCESS) != oa_impl;
				wrong += (impl->matches_fmtp("octet-align=1 ; mode-set=2", impl->fmtp) == SWITCH_STATUS_SUCCESS) != oa_impl;
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check_int_equals(wrong, 0);
		}
		FST_TEST_END()

		/* a repeated octet-align: init and the matcher both use the last one */
		FST_TEST_BEGIN(amrwb_repeated_octet_align_uses_the_last)
		{
			switch_codec_t codec = { 0 };
			switch_codec_interface_t *codec_interface;
			const switch_codec_implementation_t *impl;
			int16_t pcm[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;
			int wrong = 0;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1;octet-align=0", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 33);
			switch_core_codec_destroy(&codec);

			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				switch_bool_t be_impl = strstr(impl->fmtp, "octet-align=0") ? SWITCH_TRUE : SWITCH_FALSE;

				wrong += (impl->matches_fmtp("octet-align=1;octet-align=0", impl->fmtp) == SWITCH_STATUS_SUCCESS) != be_impl;
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check_int_equals(wrong, 0);
		}
		FST_TEST_END()

		/* destroying a replaced read codec keeps the request of the one that replaced it */
		FST_TEST_BEGIN(amrwb_cmr_request_survives_the_old_read_codec)
		{
			switch_core_session_t *session;
			switch_codec_t writer = { 0 }, reader = { 0 }, reader2 = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			static const unsigned char cmr1_oa[] = { 0x10, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int ft;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&reader, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);

			fst_check(amrwb_init(&reader2, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			switch_core_session_unset_read_codec(session);
			fst_check(switch_core_session_set_read_codec(session, &reader2) == SWITCH_STATUS_SUCCESS);
			reader2.session = session;
			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&reader2, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			switch_core_codec_destroy(&reader);
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 1);

			amrwb_cmr_session_end(session, &reader2, &writer);
		}
		FST_TEST_END()

		/* suppress_cng on the encoder's session: no SID frames toward that peer */
		FST_TEST_BEGIN(amrwb_suppress_cng_session_does_not_relay_sid)
		{
			switch_core_session_t *session;
			switch_codec_t writer = { 0 }, reader = { 0 }, source = { 0 };
			static const unsigned char sid_oa[] = { 0xf0, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE], encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len, encoded_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			fst_check(amrwb_init(&source, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);

			decoded_len = sizeof(decoded);
			fst_check(switch_core_codec_decode(&source, NULL, (void *) sid_oa, sizeof(sid_oa), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			encoded_len = sizeof(encoded);
			fst_check(switch_core_codec_encode(&writer, &source, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals((encoded[1] >> 3) & 0x0f, 9);

			switch_channel_set_variable(switch_core_session_get_channel(session), "suppress_cng", "true");
			decoded_len = sizeof(decoded);
			fst_check(switch_core_codec_decode(&source, NULL, (void *) sid_oa, sizeof(sid_oa), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			encoded_len = sizeof(encoded);
			fst_check(switch_core_codec_encode(&writer, &source, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals((encoded[1] >> 3) & 0x0f, 2);

			switch_core_codec_destroy(&source);
			amrwb_cmr_session_end(session, &reader, &writer);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_encoder_mode_matches_answered_mode_set)
		{
			switch_codec_t codec = { 0 };

			/* offer without mode-set, mode-set-overwrite off: answer and encode within the configured mode-set */
			fst_requires(amrwb_init(&codec, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,1,2;"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_relayed_sid_keeps_q_bit_in_be)
		{
			switch_codec_t source_oa = { 0 }, target_be = { 0 };
			static const unsigned char sid_oa_q0[] = { 0xf0, 0x48, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE], encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len = sizeof(decoded), encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&source_oa, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&target_be, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&source_oa, NULL, (void *) sid_oa_q0, sizeof(sid_oa_q0), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&target_be, &source_oa, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(((encoded[0] & 0x07) << 1) | (encoded[1] >> 7), 9);
			fst_check_int_equals((encoded[1] >> 6) & 1, 0);
			switch_core_codec_destroy(&target_be);
			switch_core_codec_destroy(&source_oa);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_relayed_sid_carries_target_mode)
		{
			switch_codec_t source_oa = { 0 }, target_oa = { 0 };
			static const unsigned char sid_oa[] = { 0xf0, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE], encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len = sizeof(decoded), encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&source_oa, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&target_oa, "mode-set=0,1;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&source_oa, NULL, (void *) sid_oa, sizeof(sid_oa), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&target_oa, &source_oa, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(encoded_len == sizeof(sid_oa));
			fst_check_int_equals((encoded[1] >> 3) & 0x0f, 9);
			fst_check_int_equals(encoded[6] & 0x0f, 1);
			fst_check(!memcmp(encoded + 2, sid_oa + 2, 4) && (encoded[6] & 0xf0) == (sid_oa[6] & 0xf0));
			switch_core_codec_destroy(&target_oa);
			switch_core_codec_destroy(&source_oa);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_control_and_destroy_without_context)
		{
			switch_codec_t codec = { 0 };
			int32_t level = 1;

			amrwb_init(&codec, "octet-align=1", 0, fst_pool);
			fst_check(switch_core_codec_control(&codec, SCC_DEBUG, SCCT_INT, &level, SCCT_NONE, NULL, NULL, NULL) == SWITCH_STATUS_FALSE);
			fst_check(switch_core_codec_control(&codec, SCC_AUDIO_ADJUST_BITRATE, SCCT_STRING, (void *) "increase", SCCT_NONE, NULL, NULL, NULL) == SWITCH_STATUS_FALSE);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_show_prints_config_literally)
		{
			switch_stream_handle_t stream = { 0 };
			const char *literal = "x-pct=%s%s%s";

			SWITCH_STANDARD_STREAM(stream);
			switch_api_execute("amrwb_show", "", NULL, &stream);
			fst_check(stream.data && strstr((char *) stream.data, literal));
			switch_safe_free(stream.data);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_answered_mode_set_bounds_adjustments)
		{
			switch_codec_t codec = { 0 };

			/* offer without mode-set: the answered mode-set (configured 0,1,2) is binding */
			fst_requires(amrwb_init(&codec, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,1,2;"));
			amrwb_adjust(&codec, "increase");
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_mode_set_ignores_non_numeric_entries)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_init(&codec, "mode-set=2,,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=2,8;"));
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=abc,1;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=1;"));
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2,3,4,5,6,7,1,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,1,2,3,4,5,6,7,8;"));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_concealment_does_not_flood_the_log)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char reserved_oa[] = { 0xf0, 0x54 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int i;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_log_watch_start());
			for (i = 0; i < 250; i++) {
				out_len = sizeof(out);
				switch_core_codec_decode(&codec, NULL, (void *) reserved_oa, sizeof(reserved_oa), 16000, out, &out_len, &rate, &flag);
			}
			fst_requires(amrwb_log_watch_stop());
			/* the 1st of 250 concealed payloads */
			fst_check_int_equals(amrwb_warning_lines, 1);

			fst_requires(amrwb_log_watch_start());
			out_len = sizeof(out);
			switch_core_codec_decode(&codec, NULL, (void *) reserved_oa, sizeof(reserved_oa), 16000, out, &out_len, &rate, &flag);
			fst_requires(amrwb_log_watch_stop());
			switch_core_codec_destroy(&codec);
			/* and the 251st */
			fst_check_int_equals(amrwb_warning_lines, 1);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_long_fmtp_extra_is_not_truncated)
		{
			switch_codec_t codec = { 0 };
			switch_codec_interface_t *codec_interface;
			const switch_codec_implementation_t *impl;
			int offers = 0, complete = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2,3,4,5,6,7,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "x-tail=1"));
			switch_core_codec_destroy(&codec);

			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				offers++;
				complete += impl->fmtp && strstr(impl->fmtp, "x-tail=1") != NULL;
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check(offers > 0 && complete == offers);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_ignores_invalid_default_bitrate)
		{
			fst_requires(amrwb_reload("<param name=\"default-bitrate\" value=\"2\"/><param name=\"default-bitrate\" value=\"12\"/>") == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_show_has("default-bitrate: 2,"));
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_show_has("default-bitrate: 8,"));
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_overwrite_encodes_within_both_mode_sets)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_reload("<param name=\"mode-set\" value=\"0,1,2\"/><param name=\"mode-set-overwrite\" value=\"1\"/>"
									  "<param name=\"mode-set-overwrite-with-default-bitrate\" value=\"0\"/>") == SWITCH_STATUS_SUCCESS);

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2,3,4,5,6,7,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,1,2;"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);

			/* intersection */
			fst_requires(amrwb_init(&codec, "mode-set=1,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,1,2;"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			amrwb_adjust(&codec, "increase");
			amrwb_check_ft(&codec, SWITCH_TRUE, 1);
			switch_core_codec_destroy(&codec);

			/* no intersection: the offered mode-set */
			fst_requires(amrwb_init(&codec, "mode-set=7,8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 8);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 7);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 7);
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		/* mode-set-overwrite: the offer has 0,1,2, we answer 0,2,4,7 and encode within 0,2. A request
		 * the peer may send (its own mode-set) is followed within ours, others are ignored */
		FST_TEST_BEGIN(amrwb_overwrite_follows_cmr_of_the_offered_mode_set)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr1_oa[] = { 0x10, 0x7c };
			static const unsigned char cmr2_oa[] = { 0x20, 0x7c };
			static const unsigned char cmr7_oa[] = { 0x70, 0x7c };
			static const unsigned char cmr15_oa[] = { 0xf0, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_reload("<param name=\"mode-set\" value=\"0,2,4,7\"/><param name=\"mode-set-overwrite\" value=\"1\"/>"
									  "<param name=\"mode-set-overwrite-with-default-bitrate\" value=\"0\"/>") == SWITCH_STATUS_SUCCESS);

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "mode-set=0,2,4,7;"));
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);

			/* in the offered mode-set, not encoded: the allowed mode below it */
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);

			/* in our answer only, outside the offered mode-set: ignored */
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr7_oa, sizeof(cmr7_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);

			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr2_oa, sizeof(cmr2_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_oa, sizeof(cmr1_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr15_oa, sizeof(cmr15_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_overwrite_offers_the_answered_mode_set)
		{
			switch_codec_interface_t *codec_interface;
			const switch_codec_implementation_t *impl;
			int offers = 0, configured = 0;

			fst_requires(amrwb_reload("<param name=\"mode-set\" value=\"0,1,2\"/><param name=\"mode-set-overwrite\" value=\"1\"/>"
									  "<param name=\"mode-set-overwrite-with-default-bitrate\" value=\"0\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				offers++;
				configured += impl->fmtp && strstr(impl->fmtp, "mode-set=0,1,2") != NULL;
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check(offers > 0 && configured == offers);

			/* with mode-set-overwrite-with-default-bitrate: default-bitrate, not the mode-set */
			fst_requires(amrwb_reload("<param name=\"mode-set\" value=\"0,1,2\"/><param name=\"mode-set-overwrite\" value=\"1\"/>"
									  "<param name=\"default-bitrate\" value=\"1\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			offers = configured = 0;
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				offers++;
				configured += impl->fmtp && strstr(impl->fmtp, "mode-set=1") && !strstr(impl->fmtp, "mode-set=0,1,2");
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check(offers > 0 && configured == offers);
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_reload_keeps_the_configured_mode_set)
		{
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_show_has("modes: [0,1,2],"));
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amrwb_boolean_params_accept_true_and_on)
		{
			fst_requires(amrwb_reload("<param name=\"mode-set-overwrite\" value=\"true\"/>"
									  "<param name=\"mode-set-overwrite-with-default-bitrate\" value=\"false\"/>"
									  "<param name=\"debug\" value=\"on\"/>") == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_show_has("mode-set-overwrite: 1, mode-set-overwrite-with-default-bitrate: 0,"));
			fst_check(amrwb_show_has("debug: 1,"));
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		/* silence-supp-off: no SID frames toward the peer, the encoder's own frames instead */
		FST_TEST_BEGIN(amrwb_silence_supp_off_does_not_relay_sid)
		{
			switch_codec_t source_oa = { 0 }, target_oa = { 0 };
			static const unsigned char sid_oa[] = { 0xf0, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE], encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			uint32_t decoded_len = sizeof(decoded), encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_reload("<param name=\"silence-supp-off\" value=\"true\"/><param name=\"mode-set\" value=\"0,1,2\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&source_oa, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&target_oa, "mode-set=0,1;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&source_oa, NULL, (void *) sid_oa, sizeof(sid_oa), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&target_oa, &source_oa, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals((encoded[1] >> 3) & 0x0f, 1);
			switch_core_codec_destroy(&target_oa);
			switch_core_codec_destroy(&source_oa);
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		/* our re-INVITE with an fmtp of ours without octet-align (rtp_force_audio_fmtp) offered the RFC 4867 default:
		 * an answer without octet-align is bandwidth efficient, force-oa (on in the test configuration) does not
		 * apply to it */
		FST_SESSION_BEGIN(amrwb_answer_to_a_reoffer_without_octet_align)
		{
			uint8_t p = 0;
			const char *offer = "v=0\r\no=- 1 1 IN IP4 198.51.100.1\r\ns=-\r\nt=0 0\r\nm=audio 56210 RTP/AVP 104\r\nc=IN IP4 198.51.100.1\r\n"
				"a=rtpmap:104 AMR-WB/16000\r\na=fmtp:104 octet-align=1; mode-set=2\r\na=sendrecv\r\n";
			const char *sdp;

			fst_requires(amrwb_session_media(fst_session, "true") == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_media_negotiate_sdp(fst_session, offer, &p, SDP_OFFER) == 1);
			switch_core_media_gen_local_sdp(fst_session, SDP_ANSWER, "127.0.0.1", 12345, NULL, 1);
			switch_channel_mark_answered(switch_core_session_get_channel(fst_session));
			switch_channel_set_variable(switch_core_session_get_channel(fst_session), "rtp_force_audio_fmtp", "mode-set=2");
			switch_core_media_gen_local_sdp(fst_session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
			fst_requires((sdp = switch_channel_get_variable(switch_core_session_get_channel(fst_session), "rtp_local_sdp_str")));
			fst_requires(strstr(sdp, "a=fmtp:104 mode-set=2\r\n") != NULL);
			amrwb_check_int(amrwb_answer_on(fst_session, 104, "mode-set=2", SDP_ANSWER), 0);
		}
		FST_SESSION_END()

		/* an answer that puts AMR-WB on a payload type we offered for another codec (telephone-event, with an fmtp
		 * of its own): nothing we offered to fill in, the codec default applies (force-oa: octet aligned) */
		FST_SESSION_BEGIN(amrwb_answer_on_a_payload_type_we_offered_for_another_codec)
		{
			const char *sdp;

			amrwb_te = 101;
			fst_check(amrwb_session_media(fst_session, NULL) == SWITCH_STATUS_SUCCESS);
			amrwb_te = 0;
			switch_core_media_gen_local_sdp(fst_session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
			fst_requires((sdp = switch_channel_get_variable(switch_core_session_get_channel(fst_session), "rtp_local_sdp_str")));
			fst_requires(strstr(sdp, "a=rtpmap:101 telephone-event/") && strstr(sdp, "a=fmtp:101 "));
			amrwb_check_int(amrwb_answer_on(fst_session, 101, "mode-set=2", SDP_ANSWER), 1);
		}
		FST_SESSION_END()

		/* AMR-WB on a dynamic payload type below 96 (RFC 3551 does not limit them to 96-127): negotiation and
		 * SDP validation (re-INVITEs) both match it */
		FST_SESSION_BEGIN(amrwb_offer_on_a_low_dynamic_payload_type)
		{
			const char *offer = "v=0\r\no=- 1 1 IN IP4 198.51.100.1\r\ns=-\r\nt=0 0\r\nm=audio 56210 RTP/AVP 90\r\nc=IN IP4 198.51.100.1\r\n"
				"a=rtpmap:90 AMR-WB/16000\r\na=fmtp:90 octet-align=1; mode-set=2\r\na=sendrecv\r\n";
			uint8_t p = 0;
			switch_codec_t *read_codec;

			fst_requires(amrwb_session_media(fst_session, NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_core_media_validate_common_audio_sdp(fst_session, offer, SDP_OFFER) == 1);
			fst_check(switch_core_media_negotiate_sdp(fst_session, offer, &p, SDP_OFFER) == 1);
			fst_check((read_codec = switch_core_session_get_read_codec(fst_session)) && switch_core_codec_ready(read_codec) &&
					  strstr(read_codec->implementation->fmtp, "octet-align=1"));
		}
		FST_SESSION_END()

		/* strict codec matching: a re-INVITE that changes the mode-set re-creates the codec, and is answered */
		FST_SESSION_BEGIN(amrwb_strict_reoffer_mode_set_change)
		{
			uint8_t p = 0;
			switch_codec_t *read_codec;
			void *context;
			const char *sdp, *answer;
			int v;

			fst_requires(amrwb_session_media(fst_session, "true") == SWITCH_STATUS_SUCCESS);
			for (v = 1; v <= 2; v++) {
				const char *offer = switch_core_session_sprintf(fst_session,
					"v=0\r\no=- 1 %d IN IP4 198.51.100.1\r\ns=-\r\nt=0 0\r\nm=audio 56210 RTP/AVP 104\r\nc=IN IP4 198.51.100.1\r\n"
					"a=rtpmap:104 AMR-WB/16000\r\na=fmtp:104 octet-align=1; mode-set=%s\r\na=sendrecv\r\n", v, v == 1 ? "2" : "1,2");

				fst_requires(switch_core_media_negotiate_sdp(fst_session, offer, &p, SDP_OFFER) == 1);
				fst_requires((read_codec = switch_core_session_get_read_codec(fst_session)) && switch_core_codec_ready(read_codec));
				if (v == 1) {
					context = read_codec->private_info;
				} else {
					fst_check(read_codec->private_info != context);
				}
			}
			switch_core_media_gen_local_sdp(fst_session, SDP_ANSWER, "127.0.0.1", 12345, NULL, 1);
			fst_requires((sdp = switch_channel_get_variable(switch_core_session_get_channel(fst_session), "rtp_local_sdp_str")));
			fst_requires((answer = strstr(sdp, "a=fmtp:104 ")));
			fst_check(strstr(answer, "mode-set=1,2;") != NULL);
		}
		FST_SESSION_END()

		/* force-be cancels force-oa (on in the test configuration), in init and matching (both argument orders) */
		FST_TEST_BEGIN(amrwb_force_be_cancels_force_oa)
		{
			switch_codec_interface_t *codec_interface;
			const switch_codec_implementation_t *impl;
			switch_codec_t codec = { 0 };
			int16_t pcm[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t encoded_len = sizeof(encoded), rate = 16000;
			unsigned int flag = 0;
			int oa_matched = 0, be_matched = 0;

			fst_requires(amrwb_reload("<param name=\"force-oa\" value=\"1\"/><param name=\"force-be\" value=\"1\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&codec, "mode-set=2", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 33);
			switch_core_codec_destroy(&codec);
			fst_requires((codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb")));
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				if (impl->matches_fmtp && impl->matches_fmtp("mode-set=2", impl->fmtp) == SWITCH_STATUS_SUCCESS &&
					impl->matches_fmtp(impl->fmtp, "mode-set=2") == SWITCH_STATUS_SUCCESS) {
					oa_matched += strstr(impl->fmtp, "octet-align=1") != NULL;
					be_matched += strstr(impl->fmtp, "octet-align=0") != NULL;
				}
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check_int_equals(oa_matched, 0);
			fst_check_int_equals(be_matched, 1);
		}
		FST_TEST_END()

		/* volte: max-red=0; mode-change-capability=2 in answers, octet-align kept; adjust-bitrate: the codec flag */
		FST_TEST_BEGIN(amrwb_volte_and_adjust_bitrate)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_reload("<param name=\"volte\" value=\"1\"/><param name=\"adjust-bitrate\" value=\"yes\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, "octet-align=1;max-red=0;mode-change-capability=2"));
			fst_check(switch_test_flag(&codec, SWITCH_CODEC_FLAG_HAS_ADJ_BITRATE));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* force-oa (on in the test configuration) is for offers: an answer to our offer that leaves out
		 * octet-align runs what we offered on its payload type (the core fills it in) */
		FST_SESSION_BEGIN(amrwb_answer_on_our_bandwidth_efficient_type_stays_bandwidth_efficient)
		{
			amrwb_check_int(amrwb_answer_framing(fst_session, SWITCH_FALSE, "mode-set=2"), 0);
		}
		FST_SESSION_END()

		/* with force-oa in the test configuration this one would be octet aligned without the fill-in too: it
		 * catches a fill-in with the wrong value; the bandwidth-efficient tests catch a missing one */
		FST_SESSION_BEGIN(amrwb_answer_on_our_octet_aligned_type_stays_octet_aligned)
		{
			amrwb_check_int(amrwb_answer_framing(fst_session, SWITCH_TRUE, NULL), 1);
		}
		FST_SESSION_END()

		/* without an fmtp too (force-oa would make it octet aligned) */
		FST_SESSION_BEGIN(amrwb_answer_without_fmtp_on_our_bandwidth_efficient_type)
		{
			amrwb_check_int(amrwb_answer_framing(fst_session, SWITCH_FALSE, NULL), 0);
		}
		FST_SESSION_END()

		/* an answer that states octet-align is followed, also against what we offered on its payload type */
		FST_SESSION_BEGIN(amrwb_answer_stating_octet_align_is_followed)
		{
			amrwb_check_int(amrwb_answer_framing(fst_session, SWITCH_FALSE, "octet-align=1; mode-set=2"), 1);
		}
		FST_SESSION_END()

		/* early media: a 18x answer to our INVITE is negotiated as SDP_OFFER; before the leg is answered it gets
		 * the octet-align we offered too */
		FST_SESSION_BEGIN(amrwb_early_media_answer_runs_the_offered_framing)
		{
			int pt;

			fst_requires(switch_channel_direction(switch_core_session_get_channel(fst_session)) == SWITCH_CALL_DIRECTION_OUTBOUND);
			/* the fst session is answered already: back to the early phase */
			switch_channel_clear_flag(switch_core_session_get_channel(fst_session), CF_ANSWERED);
			fst_requires(amrwb_session_media(fst_session, NULL) == SWITCH_STATUS_SUCCESS);
			switch_core_media_gen_local_sdp(fst_session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
			fst_requires((pt = amrwb_local_pt(fst_session, "octet-align=0")) > 0);
			amrwb_check_int(amrwb_answer_on(fst_session, pt, "mode-set=2", SDP_OFFER), 0);
		}
		FST_SESSION_END()

		/* a payload of 12 frames written to a leg with a stereo codec: the core decodes it and expands it to
		 * two channels in place, and must leave the decoder room for that (7680 bytes would become 15360) */
		FST_SESSION_BEGIN(amrwb_multi_frame_payload_to_a_stereo_leg_fits)
		{
			switch_codec_t encoder = { 0 }, decoder = { 0 }, stereo = { 0 };
			switch_media_bug_t *bug = NULL;
			unsigned char frames[12][64], payload[1024];
			int16_t pcm[320] = { 0 };
			uint32_t len, rate = 16000;
			unsigned int flag = 0;
			switch_frame_t frame = { 0 };
			int f;

			fst_requires(amrwb_init(&encoder, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			for (f = 0; f < 12; f++) {
				len = sizeof(frames[f]);
				if (switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &len, &rate, &flag) != SWITCH_STATUS_SUCCESS) break;
			}
			switch_core_codec_destroy(&encoder);
			fst_requires(f == 12);
			fst_requires(switch_core_codec_init(&stereo, "L16", NULL, NULL, 16000, 20, 2, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
												NULL, switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS);
			if (switch_core_session_set_write_codec(fst_session, &stereo) == SWITCH_STATUS_SUCCESS &&
				amrwb_init(&decoder, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS &&
				switch_core_media_bug_add(fst_session, "amrwb_test", NULL, amrwb_write_len_bug, NULL, 0, SMBF_WRITE_REPLACE, &bug) == SWITCH_STATUS_SUCCESS) {
				frame.codec = &decoder;
				frame.data = payload;
				frame.datalen = amrwb_payload(frames, 12, SWITCH_TRUE, payload, sizeof(payload));
				frame.buflen = sizeof(payload);
				frame.timestamp = 0;
				frame.samples = 12 * 320;
				frame.rate = 16000;
				frame.channels = 1;
				amrwb_max_write_len = 0;
				fst_check(switch_core_session_write_frame(fst_session, &frame, SWITCH_IO_FLAG_NONE, 0) == SWITCH_STATUS_SUCCESS);
				fst_check(amrwb_max_write_len > 0);
				fst_check(amrwb_max_write_len <= SWITCH_RECOMMENDED_BUFFER_SIZE);
			} else {
				fst_check(!"write codec, decoder or media bug");
			}
			if (bug) {
				switch_core_media_bug_remove(fst_session, &bug);
			}
			switch_core_session_set_write_codec(fst_session, NULL);
			switch_core_codec_destroy(&decoder);
			switch_core_codec_destroy(&stereo);
		}
		FST_SESSION_END()

		/* an early-dialog UPDATE offer from the far end (the endpoint marks it CF_REMOTE_SDP_OFFER) is an offer,
		 * not an early media answer: without octet-align it is bandwidth efficient (force-oa off), also on a
		 * payload type we offered octet aligned */
		FST_SESSION_BEGIN(amrwb_early_update_offer_keeps_its_framing)
		{
			int pt;

			fst_requires(amrwb_reload("<param name=\"force-oa\" value=\"0\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_channel_direction(switch_core_session_get_channel(fst_session)) == SWITCH_CALL_DIRECTION_OUTBOUND);
			switch_channel_clear_flag(switch_core_session_get_channel(fst_session), CF_ANSWERED);
			fst_requires(amrwb_session_media(fst_session, NULL) == SWITCH_STATUS_SUCCESS);
			switch_core_media_gen_local_sdp(fst_session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
			fst_requires((pt = amrwb_local_pt(fst_session, "octet-align=1")) > 0);
			switch_channel_set_flag(switch_core_session_get_channel(fst_session), CF_REMOTE_SDP_OFFER);
			amrwb_check_int(amrwb_answer_on(fst_session, pt, "mode-set=2", SDP_OFFER), 0);
			switch_channel_clear_flag(switch_core_session_get_channel(fst_session), CF_REMOTE_SDP_OFFER);
		}
		FST_SESSION_END()

		/* a re-INVITE we send on an established call (one payload type, the negotiated one): an answer without
		 * octet-align keeps the framing we offered there, not the one of the implementation registered on that
		 * payload type number; strict matching, so a wrong framing would re-create the codec */
		FST_SESSION_BEGIN(amrwb_answer_to_our_reinvite_keeps_the_framing)
		{
			uint8_t p = 0;
			switch_codec_t *read_codec;
			const char *offer;

			fst_requires(amrwb_session_media(fst_session, "true") == SWITCH_STATUS_SUCCESS);
			/* the far end offered bandwidth efficient on payload type 100 (our octet-aligned implementation's
			 * registered number), we answered */
			offer = "v=0\r\no=- 1 1 IN IP4 198.51.100.1\r\ns=-\r\nt=0 0\r\nm=audio 56210 RTP/AVP 100\r\nc=IN IP4 198.51.100.1\r\n"
				"a=rtpmap:100 AMR-WB/16000\r\na=fmtp:100 octet-align=0; mode-set=2\r\na=sendrecv\r\n";
			fst_requires(switch_core_media_negotiate_sdp(fst_session, offer, &p, SDP_OFFER) == 1);
			switch_core_media_gen_local_sdp(fst_session, SDP_ANSWER, "127.0.0.1", 12345, NULL, 1);
			switch_channel_mark_answered(switch_core_session_get_channel(fst_session));
			fst_requires((read_codec = switch_core_session_get_read_codec(fst_session)) && strstr(read_codec->implementation->fmtp, "octet-align=0"));
			/* our re-INVITE, and its answer without octet-align */
			switch_core_media_gen_local_sdp(fst_session, SDP_OFFER, "127.0.0.1", 12345, NULL, 1);
			fst_requires(amrwb_local_pt(fst_session, "octet-align=0") == 100);
			amrwb_check_int(amrwb_answer_on(fst_session, 100, "mode-set=2", SDP_ANSWER), 0);
		}
		FST_SESSION_END()

		/* an offer with ptime 40 only near-matches (20 ms implementations): the implementation of the offered
		 * framing is kept, so the same offer again keeps the codec */
		FST_SESSION_BEGIN(amrwb_near_match_keeps_the_framing)
		{
			switch_codec_t *read_codec;
			void *context = NULL;
			uint8_t p = 0;
			int v;

			fst_requires(amrwb_session_media(fst_session, "true") == SWITCH_STATUS_SUCCESS);
			for (v = 1; v <= 2; v++) {
				const char *offer = switch_core_session_sprintf(fst_session,
					"v=0\r\no=- 1 %d IN IP4 198.51.100.1\r\ns=-\r\nt=0 0\r\nm=audio 56210 RTP/AVP 104\r\nc=IN IP4 198.51.100.1\r\n"
					"a=rtpmap:104 AMR-WB/16000\r\na=fmtp:104 octet-align=1; mode-set=2\r\na=ptime:40\r\na=sendrecv\r\n", v);

				fst_check(switch_core_media_negotiate_sdp(fst_session, offer, &p, SDP_OFFER) == 1);
				if (!(read_codec = switch_core_session_get_read_codec(fst_session)) || !switch_core_codec_ready(read_codec)) {
					fst_check(!"no read codec");
					break;
				}
				fst_check(strstr(read_codec->implementation->fmtp, "octet-align=1") != NULL);
				if (v == 1) {
					context = read_codec->private_info;
				} else {
					fst_check(read_codec->private_info == context);
				}
			}
		}
		FST_SESSION_END()

		/* matches_fmtp: force-oa applies to the far end's fmtp in either argument order */
		FST_TEST_BEGIN(amrwb_matches_fmtp_in_both_orders)
		{
			switch_codec_interface_t *codec_interface = switch_loadable_module_get_codec_interface("AMR-WB", "mod_amrwb");
			const switch_codec_implementation_t *impl;
			int oa_matched = 0, be_matched = 0;

			fst_requires(codec_interface);
			for (impl = codec_interface->implementations; impl; impl = impl->next) {
				if (!impl->matches_fmtp) continue;
				if (impl->matches_fmtp("mode-set=2", impl->fmtp) == SWITCH_STATUS_SUCCESS && impl->matches_fmtp(impl->fmtp, "mode-set=2") == SWITCH_STATUS_SUCCESS) {
					oa_matched += strstr(impl->fmtp, "octet-align=1") != NULL;
					be_matched += strstr(impl->fmtp, "octet-align=0") != NULL;
				}
			}
			UNPROTECT_INTERFACE(codec_interface);
			fst_check_int_equals(oa_matched, 1);
			fst_check_int_equals(be_matched, 0);
		}
		FST_TEST_END()

		/* the CMR of a payload that is concealed is ignored (RFC 4867 4.3.2, 4.5.1: discarded) */
		FST_TEST_BEGIN(amrwb_concealed_payload_cmr_is_ignored)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr0_reserved_oa[] = { 0x00, 0x54 };
			static const unsigned char cmr1_reserved_be[] = { 0x15, 0x40 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_reserved_oa, sizeof(cmr0_reserved_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=0", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr1_reserved_be, sizeof(cmr1_reserved_be), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_FALSE, 2);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* switch_core_codec_reset re-inits on the same pool: the context is reused, not allocated again */
		FST_TEST_BEGIN(amrwb_reset_reuses_the_context)
		{
			switch_codec_t codec = { 0 };
			void *context;
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int i;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			context = codec.private_info;
			for (i = 0; i < 3; i++) {
				switch_core_codec_reset(&codec);
				fst_check(codec.private_info == context);
			}
			/* the request stays until the next one (RFC 4867 4.3.1) */
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 640);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* a reset (e.g. when the bridged leg stops transcoding) keeps the encoder's mode stepping and
		 * an adjust-bitrate mode */
		FST_TEST_BEGIN(amrwb_reset_keeps_the_mode_state)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;

			/* neighbor, every 2nd frame: 8 8 | CMR 0 | 7 7 6 | reset | 6 5: the step after the reset comes at
			 * the 2nd frame, as the period counts on (with the count lost it would come at once: 5 5) */
			fst_requires(amrwb_init(&codec, "mode-set=0,1,2,3,4,5,6,7,8;mode-change-neighbor=1;mode-change-period=2;octet-align=1",
									SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 8);
			amrwb_check_ft(&codec, SWITCH_TRUE, 8);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 7);
			amrwb_check_ft(&codec, SWITCH_TRUE, 7);
			amrwb_check_ft(&codec, SWITCH_TRUE, 6);
			switch_core_codec_reset(&codec);
			amrwb_check_ft(&codec, SWITCH_TRUE, 6);
			amrwb_check_ft(&codec, SWITCH_TRUE, 5);
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=0,2,5;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_adjust(&codec, "decrease");
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_reset(&codec);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			/* unknown: no change */
			amrwb_adjust(&codec, "bogus");
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* SFF_PLC: the payload that comes with a jitter buffer loss is not used (here a valid frame); every loss is
		 * decoded as a lost frame, which fades out; also as the first packet */
		FST_TEST_BEGIN(amrwb_jitter_buffer_losses_fade_out)
		{
			switch_codec_t encoder = { 0 }, codec = { 0 }, reference = { 0 };
			static const unsigned char lost_oa[] = { 0xf0, 0x74 };
			unsigned char frames[10][128], out[SWITCH_RECOMMENDED_BUFFER_SIZE], ref[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t frame_len[10], out_len, ref_len, rate = 16000;
			unsigned int flag = 0, plc;
			int16_t pcm[320];
			double energy[4] = { 0 };
			int f, i, same = 0;

			fst_requires(amrwb_init(&encoder, "mode-set=8;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_init(&codec, "mode-set=8;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(amrwb_init(&reference, "mode-set=8;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			for (f = 0; f < 10; f++) {
				/* a 500 Hz square wave */
				for (i = 0; i < 320; i++) pcm[i] = (int16_t) ((((f * 320 + i) / 16) % 2) ? 6000 : -6000);
				frame_len[f] = sizeof(frames[f]);
				fst_check(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &frame_len[f], &rate, &flag) == SWITCH_STATUS_SUCCESS);
				out_len = sizeof(out);
				fst_check(switch_core_codec_decode(&codec, NULL, frames[f], frame_len[f], 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				ref_len = sizeof(ref);
				fst_check(switch_core_codec_decode(&reference, NULL, frames[f], frame_len[f], 16000, ref, &ref_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			}

			/* four losses, with a valid frame handed in; the reference decodes lost frames */
			for (i = 0; i < 4; i++) {
				out_len = sizeof(out);
				plc = SFF_PLC;
				fst_check(switch_core_codec_decode(&codec, NULL, frames[0], frame_len[0], 16000, out, &out_len, &rate, &plc) == SWITCH_STATUS_SUCCESS);
				ref_len = sizeof(ref);
				fst_check(switch_core_codec_decode(&reference, NULL, (void *) lost_oa, sizeof(lost_oa), 16000, ref, &ref_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				same += out_len == 640 && ref_len == 640 && !memcmp(out, ref, 640);
				for (f = 0; f < 320; f++) energy[i] += (double) ((int16_t *) out)[f] * ((int16_t *) out)[f];
			}
			fst_check_int_equals(same, 4);
			fst_check(energy[3] < energy[0] && energy[0] > 0);

			/* the first packet of a call */
			{
				switch_codec_t fresh = { 0 };

				fst_check(amrwb_init(&fresh, "mode-set=8;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				out_len = sizeof(out);
				plc = SFF_PLC;
				fst_check(switch_core_codec_decode(&fresh, NULL, frames[0], frame_len[0], 16000, out, &out_len, &rate, &plc) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, 640);
				switch_core_codec_destroy(&fresh);
			}

			switch_core_codec_destroy(&reference);
			switch_core_codec_destroy(&codec);
			switch_core_codec_destroy(&encoder);
		}
		FST_TEST_END()

		/* a payload concealed for want of output room: its CMR is ignored too; no payload: a lost frame, no WARNING */
		FST_TEST_BEGIN(amrwb_conceals_without_side_effects)
		{
			switch_codec_t codec = { 0 };
			/* CMR 0, three SPEECH_LOST frames */
			static const unsigned char three_lost_oa[] = { 0x00, 0xf4, 0xf4, 0x74 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&codec, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			/* an empty payload first, on the fresh codec: the WARNING would come at the 1st concealment */
			fst_requires(amrwb_log_watch_start());
			out_len = sizeof(out);
			fst_check(switch_core_codec_decode(&codec, NULL, (void *) three_lost_oa, 0, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 640);
			fst_requires(amrwb_log_watch_stop());
			fst_check_int_equals(amrwb_warning_lines, 0);

			out_len = 640;
			fst_check(switch_core_codec_decode(&codec, NULL, (void *) three_lost_oa, sizeof(three_lost_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 640);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			switch_core_codec_destroy(&codec);
			/* the empty payload decodes as a lost frame */
			fst_check(amrwb_decodes_as_lost("mode-set=0,1,2;octet-align=1", three_lost_oa, 0, fst_pool));
		}
		FST_TEST_END()

		/* silence-supp-off: suppress_cng on the session of the codec */
		FST_TEST_BEGIN(amrwb_silence_supp_off_sets_suppress_cng)
		{
			switch_core_session_t *session = NULL;
			switch_call_cause_t cause;
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_reload("<param name=\"silence-supp-off\" value=\"true\"/>") == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_ivr_originate(NULL, &session, &cause, "null/amrwb-cng", 0, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(!switch_channel_var_true(switch_core_session_get_channel(session), "suppress_cng"));
			if (amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, switch_core_session_get_pool(session)) == SWITCH_STATUS_SUCCESS) {
				fst_check(switch_channel_var_true(switch_core_session_get_channel(session), "suppress_cng"));
				switch_core_codec_destroy(&codec);
			} else {
				fst_check(!"codec init");
			}
			switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
			switch_core_session_rwunlock(session);
			fst_requires(amrwb_reload(NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()

		/* every mode: payload sizes of RFC 4867 4.3/4.4, the same frame in both formats, the same audio */
		FST_TEST_BEGIN(amrwb_encodes_every_mode_in_both_formats)
		{
			static const int bytes[] = { 17, 23, 32, 36, 40, 46, 50, 58, 60 };
			int m, i, wrong_len = 0, wrong_bits = 0, wrong_audio = 0;

			for (m = 0; m < 9; m++) {
				char fmtp_oa[64], fmtp_be[64];
				switch_codec_t enc_oa = { 0 }, enc_be = { 0 };
				int16_t pcm[320];
				unsigned char oa[1][64], be[SWITCH_RECOMMENDED_BUFFER_SIZE], expected[SWITCH_RECOMMENDED_BUFFER_SIZE];
				uint32_t oa_len = sizeof(oa[0]), be_len = sizeof(be), expected_len, rate = 16000;
				unsigned int flag = 0;

				switch_snprintf(fmtp_oa, sizeof(fmtp_oa), "mode-set=%d;octet-align=1", m);
				switch_snprintf(fmtp_be, sizeof(fmtp_be), "mode-set=%d;octet-align=0", m);
				for (i = 0; i < 320; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000.0));
				fst_requires(amrwb_init(&enc_oa, fmtp_oa, SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_requires(amrwb_init(&enc_be, fmtp_be, SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_requires(switch_core_codec_encode(&enc_oa, NULL, pcm, sizeof(pcm), 16000, oa[0], &oa_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				fst_requires(switch_core_codec_encode(&enc_be, NULL, pcm, sizeof(pcm), 16000, be, &be_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				switch_core_codec_destroy(&enc_be);
				switch_core_codec_destroy(&enc_oa);

				wrong_len += oa_len != (uint32_t) (2 + bytes[m]) || be_len != (uint32_t) (amrwb_test_frame_bits[m] + 10 + 7) / 8 || ((oa[0][1] >> 3) & 0x0f) != m;
				expected_len = amrwb_payload(oa, 1, SWITCH_FALSE, expected, sizeof(expected));
				wrong_bits += expected_len != be_len || memcmp(expected, be, be_len);
				{
					switch_codec_t dec_oa = { 0 }, dec_be = { 0 };
					unsigned char out_oa[SWITCH_RECOMMENDED_BUFFER_SIZE], out_be[SWITCH_RECOMMENDED_BUFFER_SIZE];
					uint32_t len_oa = sizeof(out_oa), len_be = sizeof(out_be);

					fst_requires(amrwb_init(&dec_oa, fmtp_oa, SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
					fst_requires(amrwb_init(&dec_be, fmtp_be, SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
					fst_requires(switch_core_codec_decode(&dec_oa, NULL, oa[0], oa_len, 16000, out_oa, &len_oa, &rate, &flag) == SWITCH_STATUS_SUCCESS);
					fst_requires(switch_core_codec_decode(&dec_be, NULL, be, be_len, 16000, out_be, &len_be, &rate, &flag) == SWITCH_STATUS_SUCCESS);
					wrong_audio += len_oa != 640 || len_be != 640 || memcmp(out_oa, out_be, 640) || !amrwb_nonzero(out_oa, 640);
					switch_core_codec_destroy(&dec_be);
					switch_core_codec_destroy(&dec_oa);
				}
			}

			fst_check_int_equals(wrong_len, 0);
			fst_check_int_equals(wrong_bits, 0);
			fst_check_int_equals(wrong_audio, 0);
		}
		FST_TEST_END()

		/* 12 frames per payload (240 ms) are decoded, 13 are not */
		FST_TEST_BEGIN(amrwb_decodes_at_most_12_frames)
		{
			switch_codec_t codec = { 0 };
			unsigned char payload[16], out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int n;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			for (n = 12; n <= 13; n++) {
				/* CMR 15, then NO_DATA ToCs: F set on all but the last */
				payload[0] = 0xf0;
				memset(payload + 1, 0xfc, n - 1);
				payload[n] = 0x7c;
				out_len = sizeof(out);
				fst_requires(switch_core_codec_decode(&codec, NULL, payload, n + 1, 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, n == 12 ? 12 * 640 : 640);
			}
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* no more audio than the RTP timestamps advance */
		FST_TEST_BEGIN(amrwb_timestamps_bound_the_decoded_audio)
		{
			switch_codec_t codec = { 0 };
			switch_frame_t frame = { 0 };
			/* three NO_DATA frames: 60 ms */
			static const unsigned char three_oa[] = { 0xf0, 0xfc, 0xfc, 0x7c };
			const struct { uint32_t ts; uint32_t len; } cases[] = {
				{ 0, 3 * 640 },
				{ 320, 640 },			/* starts 40 ms before the previous one ends */
				{ 1280, 3 * 640 },		/* right after it */
				{ 1280, 640 },			/* again */
				{ 1920, 2 * 640 },		/* 20 ms before it ends */
				{ 100000, 3 * 640 },	/* a gap */
				{ 0, 640 },				/* back: one frame, then in step again */
				{ 960, 3 * 640 },
				{ 0xfffffc00, 640 },	/* back across the wrap */
				{ 0xffffffc0, 3 * 640 },
				{ 0x380, 3 * 640 }		/* in step across the wrap */
			};
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len, rate = 16000;
			unsigned int flag = 0;
			int i, wrong = 0;

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			codec.cur_frame = &frame;
			for (i = 0; i < (int) (sizeof(cases) / sizeof(cases[0])); i++) {
				frame.timestamp = cases[i].ts;
				out_len = sizeof(out);
				fst_requires(switch_core_codec_decode(&codec, NULL, (void *) three_oa, sizeof(three_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
				wrong += out_len != cases[i].len;
			}
			/* without a frame (no timestamps): every frame */
			codec.cur_frame = NULL;
			out_len = sizeof(out);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) three_oa, sizeof(three_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(out_len, 3 * 640);
			fst_check_int_equals(wrong, 0);
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* one frame per payload (ptime 20): from 40 ms of input the first 20 ms; less than 20 ms padded with silence */
		FST_TEST_BEGIN(amrwb_encodes_one_frame_per_payload)
		{
			switch_codec_t encoder = { 0 }, reference = { 0 };
			int16_t pcm[640], half[320] = { 0 };
			unsigned char encoded[SWITCH_RECOMMENDED_BUFFER_SIZE], expected[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t encoded_len, expected_len, rate = 16000;
			unsigned int flag = 0;
			int i;

			for (i = 0; i < 640; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000.0));
			memcpy(half, pcm, 320);
			fst_requires(amrwb_init(&encoder, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&reference, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);

			encoded_len = sizeof(encoded);
			fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			expected_len = sizeof(expected);
			fst_requires(switch_core_codec_encode(&reference, NULL, pcm, 640, 16000, expected, &expected_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(encoded_len, 1 + 1 + 32);
			fst_check(encoded_len == expected_len && !memcmp(encoded, expected, encoded_len));

			encoded_len = sizeof(encoded);
			fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, 320, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			expected_len = sizeof(expected);
			fst_requires(switch_core_codec_encode(&reference, NULL, half, sizeof(half), 16000, expected, &expected_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_check(encoded_len == expected_len && !memcmp(encoded, expected, encoded_len));

			switch_core_codec_destroy(&reference);
			switch_core_codec_destroy(&encoder);
		}
		FST_TEST_END()

		/* a media bug decodes with a copy of the read codec, without a session: its CMR still reaches the write codec */
		FST_TEST_BEGIN(amrwb_media_bug_codec_passes_cmr)
		{
			switch_core_session_t *session;
			switch_codec_t writer = { 0 }, reader = { 0 }, bug = { 0 };
			switch_frame_t frame = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			int ft;

			fst_requires((session = amrwb_cmr_session(&reader, &writer, fst_pool)));
			fst_requires(switch_core_codec_copy(&reader, &bug, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_requires(!bug.session);
			frame.codec = &reader;
			bug.cur_frame = &frame;
			fst_requires(switch_core_codec_decode(&bug, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			bug.cur_frame = NULL;
			ft = amrwb_encoded_ft(&writer, SWITCH_TRUE);
			fst_check_int_equals(ft, 0);

			switch_core_codec_destroy(&bug);
			amrwb_cmr_session_end(session, &reader, &writer);
		}
		FST_TEST_END()

		/* the codec runs on the implementation (payload type) of its format, also with force-oa */
		FST_TEST_BEGIN(amrwb_runs_on_the_payload_type_of_its_format)
		{
			const struct { const char *fmtp; const char *impl; } cases[] = {
				{ "mode-set=2;octet-align=1", "octet-align=1" },
				{ "mode-set=2;octet-align=0", "octet-align=0" },
				{ "mode-set=2", "octet-align=1" }	/* force-oa=1 in the test configuration */
			};
			int i;

			for (i = 0; i < 3; i++) {
				switch_codec_t codec = { 0 };

				fst_requires(amrwb_init(&codec, cases[i].fmtp, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_check(codec.implementation && codec.implementation->fmtp && strstr(codec.implementation->fmtp, cases[i].impl));
				switch_core_codec_reset(&codec);
				fst_check(codec.implementation && codec.implementation->fmtp && strstr(codec.implementation->fmtp, cases[i].impl));
				switch_core_codec_destroy(&codec);
			}
		}
		FST_TEST_END()

		/* crc and robust-sorting offered (as 0) are in the answer (RFC 4867 8.3.1) */
		FST_TEST_BEGIN(amrwb_answer_returns_offered_options)
		{
			switch_codec_t codec = { 0 };

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1;crc=0;robust-sorting=0", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && strstr(codec.fmtp_out, ";crc=0") && strstr(codec.fmtp_out, ";robust-sorting=0") && !strstr(codec.fmtp_out, "interleaving"));
			switch_core_codec_destroy(&codec);

			fst_requires(amrwb_init(&codec, "mode-set=2;octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(codec.fmtp_out && !strstr(codec.fmtp_out, "crc") && !strstr(codec.fmtp_out, "robust-sorting") && !strstr(codec.fmtp_out, "interleaving"));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* a repeated mode-change-neighbor: the encoder and fmtp_changes_framing both use the last */
		FST_TEST_BEGIN(amrwb_repeated_mode_change_neighbor_uses_the_last)
		{
			switch_codec_t codec = { 0 };
			static const unsigned char cmr0_oa[] = { 0x00, 0x7c };
			const char *fmtp = "mode-set=0,1,2;mode-change-neighbor=1;mode-change-neighbor=0;octet-align=1";
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len = sizeof(out), rate = 16000;
			unsigned int flag = 0;
			const char *r;

			fst_requires(amrwb_init(&codec, fmtp, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			amrwb_check_ft(&codec, SWITCH_TRUE, 2);
			fst_requires(switch_core_codec_decode(&codec, NULL, (void *) cmr0_oa, sizeof(cmr0_oa), 16000, out, &out_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			/* straight to 0, not by way of 1 */
			amrwb_check_ft(&codec, SWITCH_TRUE, 0);
			r = amrwb_changes_framing(&codec, fmtp);
			fst_check(r && !strcmp(r, "false"));
			r = amrwb_changes_framing(&codec, "mode-set=0,1,2;mode-change-neighbor=1;octet-align=1");
			fst_check(r && !strcmp(r, "true"));
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* a SID relayed to a bandwidth-efficient leg carries the mode of that leg in its last 4 bits */
		FST_TEST_BEGIN(amrwb_relayed_sid_carries_target_mode_in_be)
		{
			switch_codec_t source_oa = { 0 }, target_be = { 0 };
			static const unsigned char sid_oa[] = { 0xf0, 0x4c, 0xe3, 0xdf, 0x3d, 0xe0, 0x02 };
			unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE], encoded[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			unsigned char frames[1][64] = { { 0 } }, expected[16];
			uint32_t decoded_len = sizeof(decoded), encoded_len = sizeof(encoded), expected_len, rate = 16000;
			unsigned int flag = 0;

			fst_requires(amrwb_init(&source_oa, "mode-set=0,1,2;octet-align=1", SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&target_be, "mode-set=0,1;octet-align=0", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_decode(&source_oa, NULL, (void *) sid_oa, sizeof(sid_oa), 16000, decoded, &decoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_encode(&target_be, &source_oa, decoded, decoded_len, 16000, encoded, &encoded_len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			/* the source SID with mode indication 1, bandwidth efficient */
			memcpy(frames[0], sid_oa, sizeof(sid_oa));
			frames[0][6] = (frames[0][6] & 0xf0) | 1;
			expected_len = amrwb_payload(frames, 1, SWITCH_FALSE, expected, sizeof(expected));
			fst_check(encoded_len == expected_len && !memcmp(encoded, expected, expected_len));
			switch_core_codec_destroy(&target_be);
			switch_core_codec_destroy(&source_oa);
		}
		FST_TEST_END()


		/* a payload of 3 frames is read out as 3 frames before the next packet is read */
		FST_SESSION_BEGIN_RATE(amrwb_multi_frame_payload_is_read_out_before_the_next_packet, 16000)
		{
			switch_endpoint_interface_t *endpoint = switch_loadable_module_get_endpoint_interface("null");
			switch_io_read_frame_t null_read = NULL;
			switch_codec_t encoder = { 0 }, decoder = { 0 }, other = { 0 }, be = { 0 };
			unsigned char frames[3][64], payload[512];
			int16_t pcm[320];
			uint32_t len, rate = 16000, total = 0;
			unsigned int flag = 0;
			switch_frame_t *read = NULL;
			int f, i, reads = 0, changed_reads = 0, single_stamped = 0, chunks = 0, chunks_unstamped = 0;
			uint32_t changed_len = 0;

			fst_requires(endpoint);
			for (i = 0; i < 320; i++) pcm[i] = (int16_t) (8000 * sin(2 * M_PI * 440 * i / 16000.0));
			fst_requires(amrwb_init(&encoder, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			for (f = 0; f < 3; f++) {
				len = sizeof(frames[f]);
				fst_requires(switch_core_codec_encode(&encoder, NULL, pcm, sizeof(pcm), 16000, frames[f], &len, &rate, &flag) == SWITCH_STATUS_SUCCESS);
			}
			switch_core_codec_destroy(&encoder);
			fst_requires(amrwb_init(&decoder, "octet-align=1", SWITCH_CODEC_FLAG_DECODE, switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS);

			memset(&amrwb_stub_frame, 0, sizeof(amrwb_stub_frame));
			amrwb_stub_frame.codec = &decoder;
			amrwb_stub_frame.data = payload;
			amrwb_stub_frame.datalen = amrwb_payload(frames, 3, SWITCH_TRUE, payload, sizeof(payload));
			amrwb_stub_frame.buflen = sizeof(payload);
			amrwb_stub_frame.samples = 3 * 320;
			amrwb_stub_frame.rate = 16000;
			amrwb_stub_frame.channels = 1;
			amrwb_stub_frame.m = SWITCH_TRUE;

			/* a read codec that encodes (SUCCESS, not NOOP): bandwidth efficient, the packets are octet aligned */
			fst_requires(amrwb_init(&be, "octet-align=0", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_core_codec_init(&other, "L16", NULL, NULL, 8000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
												NULL, switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS);

			/* nothing between the swap and its restore may leave the test early */
			amrwb_stub_reads = 0;
			amrwb_stub_ts = 0;
			null_read = endpoint->io_routines->read_frame;
			endpoint->io_routines->read_frame = amrwb_stub_read;
			for (i = 0; i < 9; i++) {
				if (switch_core_session_read_frame(fst_session, &read, SWITCH_IO_FLAG_NONE, 0) == SWITCH_STATUS_SUCCESS && read &&
					!switch_test_flag(read, SFF_CNG)) {
					total += read->datalen;
					/* the chunks after a packet's first carry no timestamp: the writer stamps them */
					if (i % 3) {
						fst_check(!read->timestamp && !read->m);
					}
				}
			}
			reads = amrwb_stub_reads;

			/* what is left for one read codec is dropped when another one is set: the next read reads a packet */
			switch_core_session_read_frame(fst_session, &read, SWITCH_IO_FLAG_NONE, 0);
			if (switch_core_session_set_read_codec(fst_session, &other) == SWITCH_STATUS_SUCCESS) {
				changed_reads = amrwb_stub_reads;
				changed_len = switch_core_session_read_frame(fst_session, &read, SWITCH_IO_FLAG_NONE, 0) == SWITCH_STATUS_SUCCESS && read ? read->datalen : 0;
				changed_reads = amrwb_stub_reads - changed_reads;
				switch_core_session_set_read_codec(fst_session, NULL);
			}

			/* re-encoded, after the 8 kHz codec (its resampler must not stay): a one-frame packet keeps its timestamp
			 * and marker, the chunks of a 3-frame one get none */
			if (switch_core_session_set_read_codec(fst_session, &be) == SWITCH_STATUS_SUCCESS) {
				amrwb_stub_frame.datalen = amrwb_payload(frames, 1, SWITCH_TRUE, payload, sizeof(payload));
				amrwb_stub_frame.samples = 320;
				if (switch_core_session_read_frame(fst_session, &read, SWITCH_IO_FLAG_NONE, 0) == SWITCH_STATUS_SUCCESS && read &&
					read->codec == &be && read->timestamp && read->m) {
					single_stamped = 1;
				}
				amrwb_stub_frame.datalen = amrwb_payload(frames, 3, SWITCH_TRUE, payload, sizeof(payload));
				amrwb_stub_frame.samples = 3 * 320;
				for (i = 0; i < 3; i++) {
					if (switch_core_session_read_frame(fst_session, &read, SWITCH_IO_FLAG_NONE, 0) == SWITCH_STATUS_SUCCESS && read &&
						read->codec == &be) {
						chunks++;
						chunks_unstamped += !read->timestamp && !read->m;
					}
				}
				switch_core_session_set_read_codec(fst_session, NULL);
			}
			endpoint->io_routines->read_frame = null_read;
			UNPROTECT_INTERFACE(endpoint);

			amrwb_check_int(reads, 3);
			amrwb_check_int(total, 9 * 640);
			amrwb_check_int(changed_reads, 1);
			amrwb_check_int(changed_len, 320);
			amrwb_check_int(single_stamped, 1);
			amrwb_check_int(chunks, 3);
			amrwb_check_int(chunks_unstamped, 3);
			switch_core_codec_destroy(&be);
			switch_core_codec_destroy(&other);
			switch_core_codec_destroy(&decoder);
		}
		FST_SESSION_END()

		/* payloads pass to a leg of the same implementation only within its mode-set */
		FST_TEST_BEGIN(amrwb_passes_only_within_the_other_legs_mode_set)
		{
			switch_codec_t from = { 0 }, to = { 0 };
			const char *to_fmtps[] = { "octet-align=1; mode-set=2", "octet-align=1; mode-set=2,8", "octet-align=1" };
			const char *expected[] = { "false", "true", "true" };
			int i;

			fst_requires(amrwb_init(&from, "octet-align=1; mode-set=8", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_test_flag(&from, SWITCH_CODEC_FLAG_CHECK_PASSTHROUGH));
			for (i = 0; i < 3; i++) {
				fst_requires(amrwb_init(&to, to_fmtps[i], SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
				fst_check_string_equals(amrwb_passes_to(&from, &to), expected[i]);
				switch_core_codec_destroy(&to);
			}
			switch_core_codec_destroy(&from);
		}
		FST_TEST_END()

		FST_SESSION_BEGIN_RATE(amrwb_passthrough_is_transcoded_to_the_other_legs_mode_set, 16000)
		{
			switch_bool_t same;

			amrwb_check_int(amrwb_forwarded_ft(fst_session, fst_pool, "octet-align=1; mode-set=2", &same), 2);
			fst_check(!same);
			amrwb_check_int(amrwb_forwarded_ft(fst_session, fst_pool, "octet-align=1; mode-set=2,8", &same), 8);
			fst_check(same);
			amrwb_check_int(amrwb_forwarded_ft(fst_session, fst_pool, "octet-align=1", &same), 8);
			fst_check(same);

			/* every frame of a refused payload is re-encoded, not only the first */
			amrwb_payload_frames = 3;
			amrwb_check_int(amrwb_forwarded_ft(fst_session, fst_pool, "octet-align=1; mode-set=2", &same), 2);
			amrwb_check_int(amrwb_writes, 3);
			amrwb_payload_frames = 1;
		}
		FST_SESSION_END()

		/* no SID frames to a leg that takes none from a leg that may send them */
		FST_SESSION_BEGIN(amrwb_passes_no_sid_to_a_leg_without_silence_suppression)
		{
			switch_codec_t from = { 0 }, to = { 0 };
			int i;

			fst_requires(amrwb_init(&from, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amrwb_init(&to, "octet-align=1", SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
									switch_core_session_get_pool(fst_session)) == SWITCH_STATUS_SUCCESS);
			fst_check_string_equals(amrwb_passes_to(&from, &to), "true");
			fst_check_string_equals(amrwb_transcodes_dtx_to(&from, &to), "true");
			switch_channel_set_variable(switch_core_session_get_channel(fst_session), "suppress_cng", "true");
			/* read again within 50 calls, about a second of frames */
			for (i = 0; i < 50 && !strcmp(switch_str_nil(amrwb_passes_to(&from, &to)), "true"); i++);
			fst_check(i < 50);
			fst_check_string_equals(amrwb_passes_to(&from, &to), "false");
			fst_check_string_equals(amrwb_transcodes_dtx_to(&from, &to), "false");
			fst_check_string_equals(amrwb_passes_to(&to, &from), "true");
			switch_channel_set_variable(switch_core_session_get_channel(fst_session), "suppress_cng", NULL);
			switch_core_codec_destroy(&to);
			switch_core_codec_destroy(&from);
		}
		FST_SESSION_END()
	}
	FST_SUITE_END()
}
FST_CORE_END()
#endif 
