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
 * test_amr.c -- tests mod_amr
 *
 */

#ifndef AMR_PASSTHROUGH
#include <switch.h>
#include <stdlib.h>

#include <test/switch_test.h>
#include <math.h>

/* CMR 15, TOC FT=8 (SID) Q=1, SID parameters with STI=1 (SID_UPDATE), octet aligned */
static const uint8_t amr_sid_oa[] = { 0xf0, 0x44, 0x12, 0x34, 0x56, 0x78, 0x90 };

static double amr_rms(const unsigned char *pcm, uint32_t len)
{
	const int16_t *s = (const int16_t *) pcm;
	double sum = 0;
	uint32_t i, n = len / 2;

	for (i = 0; i < n; i++) {
		sum += (double) s[i] * s[i];
	}
	return n ? sqrt(sum / n) : 0;
}

static switch_status_t amr_decode_payload(switch_codec_t *codec, const uint8_t *payload, uint32_t len, unsigned char *out, uint32_t *out_len)
{
	uint32_t rate = 8000;
	unsigned int flag = 0;

	*out_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
	return switch_core_codec_decode(codec, NULL, (void *) payload, len, 8000, out, out_len, &rate, &flag);
}

/* the codec's answer to "in_dtx": the core asks before leaving an empty slot to the decoder */
static switch_bool_t amr_in_dtx(switch_codec_t *codec)
{
	switch_codec_control_type_t rtype = SCCT_NONE;
	void *ret = NULL;

	switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "in_dtx", SCCT_NONE, NULL, &rtype, &ret);
	return (rtype == SCCT_STRING && ret && !strcmp((const char *) ret, "true")) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* an empty slot: what the core asks a native DTX decoder to fill between silence descriptors */
static switch_status_t amr_decode_empty_slot(switch_codec_t *codec, unsigned char *out, uint32_t *out_len)
{
	unsigned char none[1] = { 0 };
	uint32_t rate = 8000;
	unsigned int flag = SFF_CNG;

	*out_len = SWITCH_RECOMMENDED_BUFFER_SIZE;
	return switch_core_codec_decode(codec, NULL, none, 0, 8000, out, out_len, &rate, &flag);
}

static switch_status_t amr_init_oa(switch_codec_t *codec, switch_memory_pool_t *pool)
{
	switch_codec_settings_t codec_settings = {{ 0 }};

	return switch_core_codec_init(codec, "AMR", "mod_amr", "octet-align=1", 8000, 20, 1,
								  SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, &codec_settings, pool);
}

#define AMR_FMTP_OA "octet-align=1; mode-set=5"
#define AMR_FMTP_BE "mode-set=5"

typedef struct {
	int negotiated;
	int decoded;
	int codec_reset;
	int answer_octet_align;
	int stale_decode_failures;
	int framing_stale;
} amr_reoffer_result_t;

static const char *amr_offer(switch_core_session_t *session, int version, const char *fmtp)
{
	return switch_core_session_sprintf(session,
		"v=0\r\n"
		"o=- 1 %d IN IP4 198.51.100.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=audio 56210 RTP/AVP 96\r\n"
		"c=IN IP4 198.51.100.1\r\n"
		"a=rtpmap:96 AMR/8000\r\n"
		"a=fmtp:96 %s\r\n"
		"a=sendrecv\r\n", version, fmtp);
}

/* an offer without a=fmtp: RFC 4867 defaults, bandwidth efficient */
static const char *amr_offer_without_fmtp(switch_core_session_t *session, int version)
{
	return switch_core_session_sprintf(session,
		"v=0\r\n"
		"o=- 1 %d IN IP4 198.51.100.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=audio 56210 RTP/AVP 96\r\n"
		"c=IN IP4 198.51.100.1\r\n"
		"a=rtpmap:96 AMR/8000\r\n"
		"a=sendrecv\r\n", version);
}

static const char *amr_offer_two_maps(switch_core_session_t *session, int version, const char *fmtp_96, const char *fmtp_97)
{
	return switch_core_session_sprintf(session,
		"v=0\r\n"
		"o=- 1 %d IN IP4 198.51.100.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"m=audio 56210 RTP/AVP 96 97\r\n"
		"c=IN IP4 198.51.100.1\r\n"
		"a=rtpmap:96 AMR/8000\r\n"
		"a=fmtp:96 %s\r\n"
		"a=rtpmap:97 AMR/8000\r\n"
		"a=fmtp:97 %s\r\n"
		"a=sendrecv\r\n", version, fmtp_96, fmtp_97);
}

static int amr_answer_octet_align(switch_core_session_t *session)
{
	const char *sdp, *fmtp, *eol, *oa;

	switch_core_media_gen_local_sdp(session, SDP_ANSWER, "127.0.0.1", 12345, NULL, 1);

	if (!(sdp = switch_channel_get_variable(switch_core_session_get_channel(session), "rtp_local_sdp_str")) ||
		!(fmtp = strstr(sdp, "a=fmtp:"))) {
		return -1;
	}

	if (!(eol = strstr(fmtp, "\r\n"))) {
		eol = fmtp + strlen(fmtp);
	}

	if (!(oa = strstr(fmtp, "octet-align=")) || oa > eol) {
		return 0;
	}

	return atoi(oa + strlen("octet-align="));
}

static switch_status_t amr_encode_frame(switch_memory_pool_t *pool, const char *fmtp, uint8_t *pkt, uint32_t *pkt_len)
{
	switch_codec_t codec = { 0 };
	switch_codec_settings_t codec_settings = {{ 0 }};
	int16_t pcm[160];
	uint32_t seed = 12345, rate = 8000, flags = 0;
	switch_status_t status;
	int i;

	for (i = 0; i < 160; i++) {
		seed = seed * 1103515245 + 12345;
		pcm[i] = (int16_t) ((int) ((seed >> 16) & 0x3fff) - 0x2000);
	}

	if (switch_core_codec_init(&codec, "AMR", "mod_amr", fmtp, 8000, 20, 1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, &codec_settings, pool) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	status = switch_core_codec_encode(&codec, NULL, pcm, sizeof(pcm), 8000, pkt, pkt_len, &rate, &flags);
	switch_core_codec_destroy(&codec);

	return status;
}

static int amr_decodes_as(switch_codec_t *codec, switch_memory_pool_t *pool, const char *fmtp, uint8_t *pkt, uint32_t pkt_len)
{
	switch_codec_t ref_codec = { 0 };
	switch_codec_settings_t codec_settings = {{ 0 }};
	unsigned char ref[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
	unsigned char got[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
	uint32_t ref_len = sizeof(ref), got_len = sizeof(got), rate = 8000, flags = 0;
	switch_status_t ref_status, got_status;

	if (switch_core_codec_init(&ref_codec, "AMR", "mod_amr", fmtp, 8000, 20, 1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, &codec_settings, pool) != SWITCH_STATUS_SUCCESS) {
		return 0;
	}

	ref_status = switch_core_codec_decode(&ref_codec, NULL, pkt, pkt_len, 8000, ref, &ref_len, &rate, &flags);
	switch_core_codec_destroy(&ref_codec);

	got_status = switch_core_codec_decode(codec, NULL, pkt, pkt_len, 8000, got, &got_len, &rate, &flags);

	return ref_status == SWITCH_STATUS_SUCCESS && got_status == SWITCH_STATUS_SUCCESS &&
		ref_len == 320 && got_len == ref_len && !memcmp(ref, got, ref_len);
}

static int amr_decode_failures(switch_codec_t *codec, switch_memory_pool_t *pool, const char *fmtp, int frames)
{
	switch_codec_t enc_codec = { 0 };
	switch_codec_settings_t codec_settings = {{ 0 }};
	unsigned char decoded[SWITCH_RECOMMENDED_BUFFER_SIZE];
	uint8_t pkt[64];
	int16_t pcm[160];
	uint32_t seed = 54321, pkt_len, decoded_len, rate, flags;
	int f, i, failures = 0;

	if (switch_core_codec_init(&enc_codec, "AMR", "mod_amr", fmtp, 8000, 20, 1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, &codec_settings, pool) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}

	for (f = 0; f < frames; f++) {
		for (i = 0; i < 160; i++) {
			seed = seed * 1103515245 + 12345;
			pcm[i] = (int16_t) ((int) ((seed >> 16) & 0x3fff) - 0x2000);
		}

		pkt_len = sizeof(pkt);
		rate = 8000;
		flags = 0;

		if (switch_core_codec_encode(&enc_codec, NULL, pcm, sizeof(pcm), 8000, pkt, &pkt_len, &rate, &flags) != SWITCH_STATUS_SUCCESS) {
			failures = -1;
			break;
		}

		decoded_len = sizeof(decoded);

		if (switch_core_codec_decode(codec, NULL, pkt, pkt_len, 8000, decoded, &decoded_len, &rate, &flags) != SWITCH_STATUS_SUCCESS) {
			failures++;
		}
	}

	switch_core_codec_destroy(&enc_codec);

	return failures;
}

static int amr_framing_changes(switch_codec_t *codec, const char *fmtp)
{
	switch_codec_control_type_t reply_type = SCCT_NONE;
	void *reply = NULL;

	return switch_core_codec_control(codec, SCC_CODEC_SPECIFIC, SCCT_STRING, (void *) "fmtp_changes_framing",
									 SCCT_STRING, (void *) fmtp, &reply_type, &reply) == SWITCH_STATUS_SUCCESS &&
		reply_type == SCCT_STRING && switch_true((const char *) reply);
}

static amr_reoffer_result_t amr_reoffer(switch_core_session_t *session, const char *strict,
										const char *first_fmtp, const char *second_offer, const char *frame_fmtp)
{
	amr_reoffer_result_t result = { 0 };
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_memory_pool_t *pool = switch_core_session_get_pool(session);
	switch_media_handle_t *media_handle = NULL;
	switch_core_media_params_t *mparams;
	switch_codec_t *read_codec;
	void *initial_context;
	uint8_t pkt[64] = { 0 };
	uint32_t pkt_len = sizeof(pkt);
	uint8_t p = 0;

	if (strict) {
		switch_channel_set_variable(channel, "telnyx-strict-codec-match", strict);
	}

	mparams = switch_core_session_alloc(session, sizeof(switch_core_media_params_t));
	mparams->inbound_codec_string = switch_core_session_strdup(session, "AMR");
	mparams->outbound_codec_string = switch_core_session_strdup(session, "AMR");
	mparams->rtpip = switch_core_session_strdup(session, "127.0.0.1");

	if (switch_media_handle_create(&media_handle, session, mparams) != SWITCH_STATUS_SUCCESS ||
		switch_core_media_prepare_codecs(session, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS ||
		switch_core_media_negotiate_sdp(session, amr_offer(session, 1, first_fmtp), &p, SDP_OFFER) != 1 ||
		!(read_codec = switch_core_session_get_read_codec(session)) || !switch_core_codec_ready(read_codec)) {
		return result;
	}

	initial_context = read_codec->private_info;

	if (switch_core_media_negotiate_sdp(session, second_offer, &p, SDP_OFFER) != 1 ||
		!(read_codec = switch_core_session_get_read_codec(session)) || !switch_core_codec_ready(read_codec)) {
		return result;
	}

	result.negotiated = 1;
	result.codec_reset = read_codec->private_info != initial_context;
	result.framing_stale = amr_framing_changes(read_codec, frame_fmtp);

	if (amr_encode_frame(pool, frame_fmtp, pkt, &pkt_len) == SWITCH_STATUS_SUCCESS && pkt_len > 20) {
		result.decoded = amr_decodes_as(read_codec, pool, frame_fmtp, pkt, pkt_len);
	}

	result.answer_octet_align = amr_answer_octet_align(session);
	result.stale_decode_failures = amr_decode_failures(read_codec, pool, first_fmtp, 50);

	return result;
}

static switch_xml_t amr_force_oa_config(const char *section, const char *tag_name, const char *key_name, const char *key_value,
										 switch_event_t *params, void *user_data)
{
	if (zstr(section) || strcmp(section, "configuration") || zstr(key_value) || strcmp(key_value, "amr.conf")) {
		return NULL;
	}

	return switch_xml_parse_str_dup(
		"<document type=\"freeswitch/xml\">"
		"<section name=\"configuration\">"
		"<configuration name=\"amr.conf\"><settings><param name=\"force-oa\" value=\"1\"/></settings></configuration>"
		"</section>"
		"</document>");
}

static switch_status_t amr_reload_module(void)
{
	const char *err = NULL;

	if (switch_loadable_module_unload_module(SWITCH_GLOBAL_dirs.mod_dir, "mod_amr", SWITCH_FALSE, &err) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	return switch_loadable_module_load_module(SWITCH_GLOBAL_dirs.mod_dir, "mod_amr", SWITCH_TRUE, &err);
}

static char *amr_test_settings;

static switch_xml_t amr_settings_config(const char *section, const char *tag_name, const char *key_name, const char *key_value,
										switch_event_t *params, void *user_data)
{
	if (!amr_test_settings || zstr(section) || strcmp(section, "configuration") || zstr(key_value) || strcmp(key_value, "amr.conf")) {
		return NULL;
	}

	return switch_xml_parse_str_dup(amr_test_settings);
}

static switch_status_t amr_load_settings(switch_memory_pool_t *pool, int volte, const char *mode_set, const char *fmtp_extra)
{
	switch_status_t status;

	amr_test_settings = switch_core_sprintf(pool,
		"<document type=\"freeswitch/xml\">"
		"<section name=\"configuration\">"
		"<configuration name=\"amr.conf\"><settings>"
		"<param name=\"default-bitrate\" value=\"7\"/>"
		"<param name=\"adjust-bitrate\" value=\"1\"/>"
		"<param name=\"volte\" value=\"%d\"/>"
		"%s%s%s%s%s%s"
		"</settings></configuration>"
		"</section>"
		"</document>", volte,
		mode_set ? "<param name=\"mode-set\" value=\"" : "", mode_set ? mode_set : "", mode_set ? "\"/>" : "",
		fmtp_extra ? "<param name=\"fmtp-extra\" value=\"" : "", fmtp_extra ? fmtp_extra : "", fmtp_extra ? "\"/>" : "");

	switch_xml_bind_search_function(amr_settings_config, switch_xml_parse_section_string("configuration"), NULL);
	status = amr_reload_module();
	switch_xml_unbind_search_function_ptr(amr_settings_config);
	amr_test_settings = NULL;

	return status;
}

static const char *amr_fmtp_out(switch_memory_pool_t *pool, const char *fmtp)
{
	switch_codec_t codec = { 0 };
	switch_codec_settings_t codec_settings = {{ 0 }};
	const char *fmtp_out;

	if (switch_core_codec_init(&codec, "AMR", "mod_amr", fmtp, 8000, 20, 1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, &codec_settings, pool) != SWITCH_STATUS_SUCCESS) {
		return "(codec init failed)";
	}

	fmtp_out = switch_core_strdup(pool, codec.fmtp_out ? codec.fmtp_out : "(null)");
	switch_core_codec_destroy(&codec);

	return fmtp_out;
}

FST_CORE_BEGIN(".")
{
	FST_SUITE_BEGIN(test_amr)
	{
		FST_SETUP_BEGIN()
		{
			fst_requires_module("mod_loopback");
			fst_requires_module("mod_amr");
		}
		FST_SETUP_END()

		FST_TEARDOWN_BEGIN()
		{
		}
		FST_TEARDOWN_END()

		FST_SESSION_BEGIN(amr_strict_reoffer_octet_aligned_to_bandwidth_efficient)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, "true", AMR_FMTP_OA, amr_offer(fst_session, 2, AMR_FMTP_BE), AMR_FMTP_BE);

			fst_requires(result.negotiated);
			fst_xcheck(result.codec_reset, "a framing change resets the codec");
			fst_xcheck(result.decoded, "bandwidth efficient frames decode after the re-offer");
			fst_xcheck(result.answer_octet_align == 0, "the answer advertises bandwidth efficient framing");
			fst_xcheck(result.stale_decode_failures == 0, "octet aligned frames sent before the answer do not fail to decode");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_strict_reoffer_bandwidth_efficient_to_octet_aligned)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, "true", AMR_FMTP_BE, amr_offer(fst_session, 2, AMR_FMTP_OA), AMR_FMTP_OA);

			fst_requires(result.negotiated);
			fst_xcheck(result.codec_reset, "a framing change resets the codec");
			fst_xcheck(result.decoded, "octet aligned frames decode after the re-offer");
			fst_xcheck(result.answer_octet_align == 1, "the answer advertises octet aligned framing");
			fst_xcheck(result.stale_decode_failures == 0, "bandwidth efficient frames sent before the answer do not fail to decode");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_strict_reoffer_mode_set_change_keeps_codec)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, "true", AMR_FMTP_OA,
													  amr_offer(fst_session, 2, "octet-align=1; mode-set=4,5"), AMR_FMTP_OA);

			fst_requires(result.negotiated);
			fst_xcheck(!result.codec_reset, "a mode-set change alone does not reset the codec");
			fst_xcheck(result.decoded, "octet aligned frames still decode");
			fst_xcheck(result.answer_octet_align == 1, "the answer still advertises octet aligned framing");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_strict_reoffer_prefers_map_with_running_framing)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, "true", AMR_FMTP_OA,
													  amr_offer_two_maps(fst_session, 2, AMR_FMTP_BE, AMR_FMTP_OA), AMR_FMTP_OA);

			fst_requires(result.negotiated);
			fst_xcheck(result.decoded, "octet aligned frames still decode");
			fst_xcheck(result.answer_octet_align == 1, "the answer keeps octet aligned framing");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_reoffer_octet_aligned_to_bandwidth_efficient)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, NULL, AMR_FMTP_OA, amr_offer(fst_session, 2, AMR_FMTP_BE), AMR_FMTP_BE);

			fst_requires(result.negotiated);
			fst_xcheck(result.codec_reset, "without strict matching a framing change still resets the codec");
			fst_xcheck(!result.framing_stale, "the codec runs the new framing");
			fst_xcheck(result.decoded, "bandwidth efficient frames decode after the re-offer");
			fst_xcheck(result.answer_octet_align == 0, "the answer advertises bandwidth efficient framing");
			fst_xcheck(result.stale_decode_failures == 0, "octet aligned frames sent before the answer do not fail to decode");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_reoffer_bandwidth_efficient_to_octet_aligned)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, NULL, AMR_FMTP_BE, amr_offer(fst_session, 2, AMR_FMTP_OA), AMR_FMTP_OA);

			fst_requires(result.negotiated);
			fst_xcheck(result.codec_reset, "without strict matching a framing change still resets the codec");
			fst_xcheck(!result.framing_stale, "the codec runs the new framing");
			fst_xcheck(result.decoded, "octet aligned frames decode after the re-offer");
			fst_xcheck(result.answer_octet_align == 1, "the answer advertises octet aligned framing");
			fst_xcheck(result.stale_decode_failures == 0, "bandwidth efficient frames sent before the answer do not fail to decode");
		}
		FST_SESSION_END()

		FST_SESSION_BEGIN(amr_reoffer_fmtp_change_without_framing_change_keeps_codec)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, NULL, AMR_FMTP_OA,
													  amr_offer(fst_session, 2, AMR_FMTP_OA "; max-red=0"), AMR_FMTP_OA);

			fst_requires(result.negotiated);
			fst_xcheck(!result.codec_reset, "without strict matching an fmtp change the codec ignores keeps the codec");
			fst_xcheck(result.decoded, "octet aligned frames still decode");
			fst_xcheck(result.answer_octet_align == 1, "the answer keeps the a=fmtp of the codec it kept");
		}
		FST_SESSION_END()

		/* a re-offer without a=fmtp (a hold re-INVITE, say) offers the RFC 4867 default, bandwidth efficient: an
		 * octet-aligned codec is re-created, and the answer does not claim octet-align=1 */
		FST_SESSION_BEGIN(amr_reoffer_without_fmtp_is_bandwidth_efficient)
		{
			amr_reoffer_result_t result = amr_reoffer(fst_session, NULL, AMR_FMTP_OA, amr_offer_without_fmtp(fst_session, 2), AMR_FMTP_BE);

			fst_requires(result.negotiated);
			fst_xcheck(result.codec_reset, "the codec is re-created bandwidth efficient");
			fst_xcheck(!result.framing_stale, "the codec runs bandwidth efficient framing");
			fst_xcheck(result.decoded, "bandwidth efficient frames decode after the re-offer");
			fst_xcheck(result.answer_octet_align != 1, "the answer does not advertise octet aligned framing");
		}
		FST_SESSION_END()

		FST_TEST_BEGIN(amr_decode) 
		{
			switch_codec_t read_codec = { 0 };
			switch_status_t status;
			switch_codec_settings_t codec_settings = {{ 0 }};
			uint32_t flags = 0;
			uint32_t rate;
			/*amr frame types*/
			static char no_data[] = "\x77\xc0";
			static char fail[] = "\x76\xc0";
			/*decode*/
			uint32_t decoded_len;
			unsigned char decbuf[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			switch_stream_handle_t stream = { 0 };

			status = switch_core_codec_init(&read_codec,
			"AMR",
			"mod_amr",
			NULL,
			8000,
			20,
			1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
			&codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			SWITCH_STANDARD_STREAM(stream);

			switch_api_execute("amr_debug", "on", NULL, &stream);

			switch_safe_free(stream.data);

			/*NO DATA = 0xf*/
			status = switch_core_codec_decode(&read_codec, NULL, &no_data, 2, 8000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			/*Invalid frame type*/
			status = switch_core_codec_decode(&read_codec, NULL, &fail, 2, 8000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status != SWITCH_STATUS_SUCCESS);

			switch_core_codec_destroy(&read_codec);
		}

		FST_TEST_END()

FST_SESSION_BEGIN(amr_strict_reoffer_forced_framing_keeps_codec)
		{
			amr_reoffer_result_t result;

			switch_xml_bind_search_function(amr_force_oa_config, switch_xml_parse_section_string("configuration"), NULL);
			fst_requires(amr_reload_module() == SWITCH_STATUS_SUCCESS);

			result = amr_reoffer(fst_session, "true", AMR_FMTP_OA, amr_offer(fst_session, 2, AMR_FMTP_BE), AMR_FMTP_OA);
			switch_xml_unbind_search_function_ptr(amr_force_oa_config);

			fst_requires(result.negotiated);
			fst_xcheck(!result.codec_reset, "with force-oa an octet-align change does not reset the codec");
			fst_xcheck(result.decoded, "octet aligned frames still decode");
			fst_xcheck(result.answer_octet_align == 1, "the answer still advertises octet aligned framing");
		}
		FST_SESSION_END()

		/* with force-oa a re-offer without a=fmtp keeps the octet-aligned codec */
		FST_SESSION_BEGIN(amr_reoffer_without_fmtp_with_force_oa_keeps_codec)
		{
			amr_reoffer_result_t result;

			switch_xml_bind_search_function(amr_force_oa_config, switch_xml_parse_section_string("configuration"), NULL);
			fst_requires(amr_reload_module() == SWITCH_STATUS_SUCCESS);

			result = amr_reoffer(fst_session, NULL, AMR_FMTP_OA, amr_offer_without_fmtp(fst_session, 2), AMR_FMTP_OA);
			switch_xml_unbind_search_function_ptr(amr_force_oa_config);

			fst_requires(result.negotiated);
			fst_xcheck(!result.codec_reset, "with force-oa the codec is kept");
			fst_xcheck(result.decoded, "octet aligned frames still decode");
			fst_xcheck(result.answer_octet_align == 1, "the answer keeps the a=fmtp of the codec it kept");
		}
		FST_SESSION_END()

FST_TEST_BEGIN(amr_decode_octet_aligned_mode_7)
		{
			switch_codec_t read_codec = { 0 };
			switch_status_t status;
			switch_codec_settings_t codec_settings = {{ 0 }};
			uint32_t flags = 0;
			uint32_t rate;
			/*CMR 7, TOC FT=7 Q=1, 31 bytes of speech*/
			uint8_t mode_7[34] = { 0x70, 0x3c };
			/*CMR 7, TOC NO_DATA Q=1*/
			static uint8_t no_data[] = { 0x70, 0x7c };
			uint32_t decoded_len;
			unsigned char decbuf[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };

			status = switch_core_codec_init(&read_codec,
			"AMR",
			"mod_amr",
			"octet-align=1",
			8000,
			20,
			1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
			&codec_settings, fst_pool);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			memset(mode_7 + 2, 0x55, sizeof(mode_7) - 2);

			decoded_len = sizeof(decbuf);
			status = switch_core_codec_decode(&read_codec, NULL, mode_7, 33, 8000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			fst_check(decoded_len == 320);

			decoded_len = sizeof(decbuf);
			status = switch_core_codec_decode(&read_codec, NULL, mode_7, 34, 8000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status != SWITCH_STATUS_SUCCESS);

			decoded_len = sizeof(decbuf);
			status = switch_core_codec_decode(&read_codec, NULL, no_data, sizeof(no_data), 8000, &decbuf, &decoded_len, &rate, &flags);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			switch_core_codec_destroy(&read_codec);
		}

		FST_TEST_END()

		/* after a SID, an empty slot is filled with the comfort noise the SID describes, at its level, for as long as
		 * the far end stays in DTX (a SID update every 8th frame) */
		FST_TEST_BEGIN(amr_empty_slot_after_sid_continues_comfort_noise)
		{
			switch_codec_t codec = { 0 };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len;
			double sid_rms, rms;
			int slot;

			fst_requires(amr_init_oa(&codec, fst_pool) == SWITCH_STATUS_SUCCESS);
			fst_requires(amr_decode_payload(&codec, amr_sid_oa, sizeof(amr_sid_oa), out, &out_len) == SWITCH_STATUS_SUCCESS);
			fst_requires(out_len == 320);
			sid_rms = amr_rms(out, out_len);
			fst_requires(sid_rms > 0);
			fst_check(amr_in_dtx(&codec));

			for (slot = 1; slot < 8 * 4; slot++) {
				if (slot % 8 == 0) {
					fst_requires(amr_decode_payload(&codec, amr_sid_oa, sizeof(amr_sid_oa), out, &out_len) == SWITCH_STATUS_SUCCESS);
					continue;
				}
				fst_check(amr_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_SUCCESS);
				fst_check_int_equals(out_len, 320);
				rms = amr_rms(out, out_len);
				fst_xcheck(rms > sid_rms / 4 && rms < sid_rms * 4, "comfort noise at the level of the SID");
			}
			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		/* no SID since the last speech frame (or none at all): an empty slot is a gap, not DTX, and is not filled */
		FST_TEST_BEGIN(amr_empty_slot_without_sid_is_not_filled)
		{
			switch_codec_t codec = { 0 };
			/* CMR 7, TOC FT=7 Q=1, 31 bytes of speech */
			uint8_t mode_7[33] = { 0x70, 0x3c };
			unsigned char out[SWITCH_RECOMMENDED_BUFFER_SIZE];
			uint32_t out_len;

			memset(mode_7 + 2, 0x55, sizeof(mode_7) - 2);
			fst_requires(amr_init_oa(&codec, fst_pool) == SWITCH_STATUS_SUCCESS);

			fst_check(!amr_in_dtx(&codec));
			fst_check(amr_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_BREAK);
			fst_check_int_equals(out_len, 0);

			/* SID, then speech: the speech ends DTX */
			fst_requires(amr_decode_payload(&codec, amr_sid_oa, sizeof(amr_sid_oa), out, &out_len) == SWITCH_STATUS_SUCCESS);
			fst_requires(amr_decode_payload(&codec, mode_7, sizeof(mode_7), out, &out_len) == SWITCH_STATUS_SUCCESS);
			fst_check(!amr_in_dtx(&codec));
			fst_check(amr_decode_empty_slot(&codec, out, &out_len) == SWITCH_STATUS_BREAK);
			fst_check_int_equals(out_len, 0);

			switch_core_codec_destroy(&codec);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amr_answer_fmtp)
		{
			static const struct {
				const char *offered;
				const char *configured;
				const char *mode_set;
			} modes[] = {
				{ NULL, NULL, NULL },
				{ "0,2,7", NULL, "mode-set=0,2,7" },
				{ NULL, "0,2,7", "mode-set=0,2,7" },
				{ "0,2,7", "4,7", "mode-set=0,2,7" }
			};
			static const char *extras[] = { NULL, "mode-change-period=2" };
			const char *empty_fmtp[] = { NULL, "" };
			int m, volte, octet_align, e, f;

			for (e = 0; e < 2; e++) {
				for (volte = 0; volte < 2; volte++) {
					for (m = 0; m < (int) (sizeof(modes) / sizeof(modes[0])); m++) {
						if (amr_load_settings(fst_pool, volte, modes[m].configured, extras[e]) != SWITCH_STATUS_SUCCESS) {
							fst_fail("mod_amr reloads with the test settings");
							continue;
						}

						for (octet_align = 0; octet_align < 2; octet_align++) {
							const char *offer = modes[m].offered ?
								switch_core_sprintf(fst_pool, "octet-align=%d; mode-set=%s", octet_align, modes[m].offered) :
								switch_core_sprintf(fst_pool, "octet-align=%d", octet_align);
							const char *expected = switch_core_sprintf(fst_pool, "%s%soctet-align=%d%s%s%s",
								modes[m].mode_set ? modes[m].mode_set : "", modes[m].mode_set ? ";" : "", octet_align,
								volte ? ";max-red=0;mode-change-capability=2" : "",
								extras[e] ? "; " : "", extras[e] ? extras[e] : "");

							fst_check_string_equals(amr_fmtp_out(fst_pool, offer), expected);
						}

						if (!modes[m].offered && !modes[m].configured) {
							for (f = 0; f < 2; f++) {
								const char *expected = switch_core_sprintf(fst_pool, "octet-align=0%s%s%s",
									volte ? ";max-red=0;mode-change-capability=2" : "",
									extras[e] ? "; " : "", extras[e] ? extras[e] : "");

								fst_check_string_equals(amr_fmtp_out(fst_pool, empty_fmtp[f]), expected);
							}
						}
					}
				}
			}

			fst_check(amr_reload_module() == SWITCH_STATUS_SUCCESS);
		}
		FST_TEST_END()
	}
	FST_SUITE_END()
}
FST_CORE_END()
#endif 
