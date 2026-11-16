/*
 * switch_ivr_bridge_dtx.c -- far-end DTX across a bridge
 *
 * Leg A: 1 frame + (period - 1) CNG frames per interval, bridge_generate_comfort_noise=true.
 * Compares frames written to leg B with frames read from leg A.
 */

#include <switch.h>
#include <test/switch_test.h>

#define DTX_PERIOD 8
#define MEASURE_MS 1000

/* silence descriptors (SID_UPDATE), bandwidth efficient as the null legs decode, sent by leg A as its one frame per
 * period */
#define AMRWB_SID_BE "f4f8f7cf780080"
#define AMR_SID_BE "f4448d159e2400"

static uint32_t frame_count(switch_core_session_t *session, const char *var)
{
	const char *count = switch_channel_get_variable(switch_core_session_get_channel(session), var);

	return count ? (uint32_t) atoi(count) : 0;
}

static switch_atomic_t tap_native_read_calls, write_replace_calls, record_calls;

#define RECORD_BUG_FLAGS (SMBF_READ_STREAM | SMBF_WRITE_STREAM | SMBF_READ_PING)

/* media bug that only reads the audio, like a recording */
static switch_bool_t record_audio_bug(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	uint8_t data[SWITCH_RECOMMENDED_BUFFER_SIZE];
	switch_frame_t frame = { 0 };

	if (type == SWITCH_ABC_TYPE_READ_PING) {
		switch_atomic_inc(&record_calls);
		frame.data = data;
		frame.buflen = sizeof(data);
		while (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS && frame.datalen) {
			frame.datalen = 0;
		}
	}

	return SWITCH_TRUE;
}

static switch_atomic_t audible_frames, silent_frames;

#define LEVEL_BUG_FLAGS (SMBF_WRITE_STREAM | SMBF_READ_PING)

/* media bug that only reads the audio written to its leg, like a recording, and sorts it into audible and silent
 * frames: comfort noise versus digital silence */
static switch_bool_t level_audio_bug(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	uint8_t data[SWITCH_RECOMMENDED_BUFFER_SIZE];
	switch_frame_t frame = { 0 };

	if (type == SWITCH_ABC_TYPE_READ_PING) {
		frame.data = data;
		frame.buflen = sizeof(data);
		/* one frame per ping: with the write stream alone the read pads, a loop would not end */
		if (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS && frame.datalen) {
			const int16_t *pcm = (const int16_t *) frame.data;
			double sum = 0;
			uint32_t i, n = frame.datalen / sizeof(int16_t);

			for (i = 0; i < n; i++) {
				sum += (double) pcm[i] * pcm[i];
			}
			switch_atomic_inc(n && sum / n >= 16 ? &audible_frames : &silent_frames);
		}
	}

	return SWITCH_TRUE;
}

/* media bug that changes the audio it replaces; counts native taps and write replacements */
static switch_bool_t replace_audio_bug(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_frame_t *frame = NULL;
	uint32_t i;

	if (type == SWITCH_ABC_TYPE_TAP_NATIVE_READ) {
		switch_atomic_inc(&tap_native_read_calls);
		return SWITCH_TRUE;
	}
	if (type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
		switch_atomic_inc(&write_replace_calls);
		frame = switch_core_media_bug_get_write_replace_frame(bug);
	} else if (type == SWITCH_ABC_TYPE_READ_REPLACE) {
		frame = switch_core_media_bug_get_read_replace_frame(bug);
	}
	if (frame && frame->data && frame->datalen) {
		int16_t *pcm = (int16_t *) frame->data;

		for (i = 0; i < frame->datalen / 2; i++) {
			pcm[i] = (int16_t) (pcm[i] / 2 + 100);
		}
		if (type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
			switch_core_media_bug_set_write_replace_frame(bug, frame);
		} else {
			switch_core_media_bug_set_read_replace_frame(bug, frame);
		}
	}

	return SWITCH_TRUE;
}

static switch_atomic_t ended_bug_calls;

/* replace bug that ends on its first replace callback, so the core prunes it */
static switch_bool_t ended_replace_bug(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	if (type == SWITCH_ABC_TYPE_READ_REPLACE || type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
		switch_atomic_inc(&ended_bug_calls);
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

/* set by a test to use another callback for its bugs */
static switch_media_bug_callback_t bug_callback_override;

/* set by a test to use another callback for leg B's bug only */
static switch_media_bug_callback_t bug_b_callback_override;

/* set by a test: flags added to leg B's bug after it is linked */
static uint32_t bug_b_set_flags;

static switch_media_bug_callback_t bug_callback(uint32_t flags)
{
	if (bug_callback_override) {
		return bug_callback_override;
	}
	return (flags & (SMBF_READ_REPLACE | SMBF_WRITE_REPLACE | SMBF_TAP_NATIVE_READ | SMBF_TAP_NATIVE_WRITE)) ? replace_audio_bug : record_audio_bug;
}

/* frames read from A vs written to B, once media flows; bug_flags_a/b: optional bug on each leg (replace_audio_bug, or
 * record_audio_bug for flags that only read); cng: bridge_generate_comfort_noise on leg A */
static switch_bool_t measure_bridge_cng(const char *codec_vars_a, const char *codec_vars_b, int dtx_period, uint32_t bug_flags_a, uint32_t bug_flags_b,
										switch_bool_t cng, uint32_t *read_from_a, uint32_t *written_to_b)
{
	switch_core_session_t *a = NULL, *b = NULL;
	switch_call_cause_t cause;
	char dial_a[256], dial_b[256];
	uint32_t read_start, write_start;
	switch_bool_t ok = SWITCH_FALSE;
	int waited;

	*read_from_a = *written_to_b = 0;

	switch_snprintf(dial_a, sizeof(dial_a), "{%s,null_dtx_period=%d,null_count_frames=true,bridge_generate_comfort_noise=%s}null/+15550001111",
					codec_vars_a, dtx_period, cng ? "true" : "false");
	switch_snprintf(dial_b, sizeof(dial_b), "{%s,null_count_frames=true}null/+15550002222", codec_vars_b);

	if (switch_ivr_originate(NULL, &a, &cause, dial_a, 5, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS || !a) {
		return SWITCH_FALSE;
	}
	if (switch_ivr_originate(NULL, &b, &cause, dial_b, 5, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS || !b) {
		switch_channel_hangup(switch_core_session_get_channel(a), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(a);
		return SWITCH_FALSE;
	}

	if (switch_ivr_uuid_bridge(switch_core_session_get_uuid(a), switch_core_session_get_uuid(b)) == SWITCH_STATUS_SUCCESS) {
		for (waited = 0; waited < 2000 && !frame_count(b, "null_write_count"); waited += 10) {
			switch_yield(10000);
		}
		/* bugs start mid-call, once media flows */
		if (bug_flags_a) {
			switch_media_bug_t *bug = NULL;
			switch_core_media_bug_add(a, "bridge_dtx_test", NULL, bug_callback(bug_flags_a), NULL, 0, bug_flags_a, &bug);
		}
		if (bug_flags_b) {
			switch_media_bug_t *bug = NULL;
			switch_core_media_bug_add(b, "bridge_dtx_test", NULL, bug_b_callback_override ? bug_b_callback_override : bug_callback(bug_flags_b),
									  NULL, 0, bug_flags_b, &bug);
			if (bug && bug_b_set_flags) {
				switch_core_media_bug_set_flag(bug, bug_b_set_flags);
			}
		}
		switch_atomic_set(&tap_native_read_calls, 0);
		switch_atomic_set(&write_replace_calls, 0);
		switch_atomic_set(&record_calls, 0);
		switch_atomic_set(&audible_frames, 0);
		switch_atomic_set(&silent_frames, 0);
		read_start = frame_count(a, "null_read_count");
		write_start = frame_count(b, "null_write_count");
		switch_yield(MEASURE_MS * 1000);
		*read_from_a = frame_count(a, "null_read_count") - read_start;
		*written_to_b = frame_count(b, "null_write_count") - write_start;
		ok = SWITCH_TRUE;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "[bridge-dtx] %s -> %s: read %u frames from leg A, wrote %u frames to leg B\n",
					  codec_vars_a, codec_vars_b, *read_from_a, *written_to_b);

	switch_channel_hangup(switch_core_session_get_channel(a), SWITCH_CAUSE_NORMAL_CLEARING);
	switch_channel_hangup(switch_core_session_get_channel(b), SWITCH_CAUSE_NORMAL_CLEARING);
	switch_core_session_rwunlock(a);
	switch_core_session_rwunlock(b);

	return ok;
}

static switch_bool_t measure_bridge_bugs(const char *codec_vars_a, const char *codec_vars_b, int dtx_period, uint32_t bug_flags_a, uint32_t bug_flags_b,
										 uint32_t *read_from_a, uint32_t *written_to_b)
{
	return measure_bridge_cng(codec_vars_a, codec_vars_b, dtx_period, bug_flags_a, bug_flags_b, SWITCH_TRUE, read_from_a, written_to_b);
}

static switch_bool_t measure_bridge_ex(const char *codec_vars_a, const char *codec_vars_b, int dtx_period, uint32_t *read_from_a, uint32_t *written_to_b)
{
	return measure_bridge_bugs(codec_vars_a, codec_vars_b, dtx_period, 0, 0, read_from_a, written_to_b);
}

static switch_bool_t measure_bridge(const char *codec_vars, uint32_t *read_from_a, uint32_t *written_to_b)
{
	return measure_bridge_ex(codec_vars, codec_vars, DTX_PERIOD, read_from_a, written_to_b);
}

FST_CORE_BEGIN("./conf")
{
FST_SUITE_BEGIN(switch_ivr_bridge_dtx)
{
	FST_SETUP_BEGIN()
	{
		fst_requires_module("mod_loopback");
		fst_requires_module("mod_amrwb");
		fst_requires_module("mod_amr");
	}
	FST_SETUP_END()

	FST_TEARDOWN_BEGIN()
	{
	}
	FST_TEARDOWN_END()

	/* native DTX passthrough: forwarded frames only, no fill */
	FST_TEST_BEGIN(test_native_dtx_passthrough_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge("null_codec=AMR-WB,rate=16000", &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_native_dtx_passthrough_forwards_frames_without_fill_amr)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge("null_codec=AMR,rate=8000", &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* far end stops sending: fill resumes after the hold-off */
	FST_TEST_BEGIN(test_native_dtx_passthrough_fills_when_far_end_stops_sending)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", 1000, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		/* everything but the hold-off is filled */
		fst_xcheck(written_to_b > 0 && written_to_b + SWITCH_NATIVE_DTX_HOLDOFF_MS / 20 + 4 >= read_from_a, "generated fill after the far end went quiet");
	}
	FST_TEST_END()

	/* transcoded pair: fill is kept */
	FST_TEST_BEGIN(test_native_dtx_transcoded_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR-WB,rate=16000", "null_codec=L16,rate=16000", DTX_PERIOD, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* write-replace bug on leg B changes the audio: B re-encodes, SIDs become speech frames, fill is kept */
	FST_TEST_BEGIN(test_native_dtx_with_write_replace_bug_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, 0, SMBF_WRITE_REPLACE,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* write-replace added to leg B's linked bug, as a second direction of uuid_audio does: fill is kept */
	FST_TEST_BEGIN(test_native_dtx_with_write_replace_flag_set_on_linked_bug_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;
		switch_bool_t ok;

		bug_b_set_flags = SMBF_WRITE_REPLACE;
		ok = measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, 0, SMBF_READ_REPLACE,
								 &read_from_a, &written_to_b);
		bug_b_set_flags = 0;
		fst_requires(ok);
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&write_replace_calls) > 0, "the write-replace bug on leg B runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* read-replace bug on leg A changes the audio before it is forwarded: fill is kept */
	FST_TEST_BEGIN(test_native_dtx_with_read_replace_bug_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, SMBF_READ_REPLACE, 0,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* a native tap on leg A leaves the frames untouched: still only the forwarded frames, no fill */
	FST_TEST_BEGIN(test_native_dtx_with_native_tap_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, SMBF_TAP_NATIVE_READ, 0,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&tap_native_read_calls) > 0, "the native tap on leg A runs");
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* native tap on leg A (its read path stays tap-only and skips the partner-bug check) and a write-replace bug on
	 * leg B that changes the audio: B re-encodes, SIDs become speech frames, fill is kept */
	FST_TEST_BEGIN(test_native_dtx_with_native_tap_and_write_replace_bug_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, SMBF_TAP_NATIVE_READ,
										 SMBF_WRITE_REPLACE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&tap_native_read_calls) > 0, "the native tap on leg A runs");
		fst_xcheck(switch_atomic_read(&write_replace_calls) > 0, "the write-replace bug on leg B runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* a recording on leg B only reads the audio, the frames are still forwarded unchanged: no fill */
	FST_TEST_BEGIN(test_native_dtx_with_recording_on_leg_b_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, 0, RECORD_BUG_FLAGS,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg B runs");
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_native_dtx_with_recording_on_leg_a_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, RECORD_BUG_FLAGS, 0,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg A runs");
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* as in production: no bridge_generate_comfort_noise, recording on the leg written to */
	FST_TEST_BEGIN(test_native_dtx_with_recording_on_leg_b_and_no_comfort_noise_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, 0, RECORD_BUG_FLAGS,
										SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg B runs");
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* recording on leg B, no bridge_generate_comfort_noise, far end stops sending: leg A's read fills again after the hold-off */
	FST_TEST_BEGIN(test_native_dtx_with_recording_on_leg_b_fills_when_far_end_stops_sending)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", 1000, 0, RECORD_BUG_FLAGS,
										SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg B runs");
		fst_xcheck(written_to_b > 0 && written_to_b + SWITCH_NATIVE_DTX_HOLDOFF_MS / 20 + 4 >= read_from_a, "fill after the far end went quiet");
	}
	FST_TEST_END()

	/* a read-replace bug on leg A that ends is pruned: native DTX resumes, no fill */
	FST_TEST_BEGIN(test_native_dtx_after_replace_bug_ends_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;
		switch_bool_t ok;

		switch_atomic_set(&ended_bug_calls, 0);
		bug_callback_override = ended_replace_bug;
		ok = measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, SMBF_READ_REPLACE, 0,
								 &read_from_a, &written_to_b);
		bug_callback_override = NULL;
		fst_requires(ok);
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&ended_bug_calls) > 0, "the replace bug on leg A ran and ended");
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* read-replace on leg B and write-replace on leg A change only the B -> A audio: A -> B stays native DTX */
	FST_TEST_BEGIN(test_native_dtx_with_read_replace_bug_on_leg_b_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, 0, SMBF_READ_REPLACE,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_native_dtx_with_write_replace_bug_on_leg_a_forwards_frames_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_bugs("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000", DTX_PERIOD, SMBF_WRITE_REPLACE, 0,
										 &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* far end in DTX (SIDs), transcoded toward a leg without native DTX, no bridge_generate_comfort_noise: leg A's decoder
	 * fills the empty slots with the comfort noise of the last SID, leg B gets a continuous stream */
	FST_TEST_BEGIN(test_native_dtx_transcoded_fills_comfort_noise_from_the_decoder)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=PCMU,rate=8000", DTX_PERIOD,
										0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "comfort noise keeps leg B continuous");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_native_dtx_transcoded_fills_comfort_noise_from_the_decoder_amr)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR,rate=8000,null_dtx_payload=" AMR_SID_BE, "null_codec=PCMU,rate=8000", DTX_PERIOD,
										0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "comfort noise keeps leg B continuous");
	}
	FST_TEST_END()

	/* speech frames with gaps, no SID: the far end is not in DTX, the gaps are not filled with comfort noise */
	FST_TEST_BEGIN(test_native_dtx_transcoded_does_not_fill_gaps_without_sid)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000", "null_codec=PCMU,rate=8000", DTX_PERIOD,
										0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the frames received reach leg B");
	}
	FST_TEST_END()

	/* the far end goes quiet after a SID: the comfort noise stops after the hold-off */
	FST_TEST_BEGIN(test_native_dtx_transcoded_comfort_noise_stops_when_far_end_stops_sending)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=PCMU,rate=8000", 1000,
										0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b <= SWITCH_NATIVE_DTX_HOLDOFF_MS / 20 + 4, "no comfort noise after the hold-off");
	}
	FST_TEST_END()

	/* passthrough with SIDs: the far end's SIDs reach leg B, no comfort noise between them */
	FST_TEST_BEGIN(test_native_dtx_passthrough_forwards_sids_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=AMR-WB,rate=16000", DTX_PERIOD,
										0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded SIDs reach leg B");
	}
	FST_TEST_END()

	/* as in production: a recording on the leg written to does not stop the comfort noise */
	FST_TEST_BEGIN(test_native_dtx_transcoded_with_recording_on_leg_b_fills_comfort_noise)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=PCMU,rate=8000", DTX_PERIOD,
										0, RECORD_BUG_FLAGS, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg B runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "comfort noise keeps leg B continuous");
	}
	FST_TEST_END()

	/* a bug on leg B: the bridge fills the empty slots with the comfort noise, not digital silence */
	FST_TEST_BEGIN(test_native_dtx_transcoded_with_bug_on_leg_b_fills_comfort_noise_not_silence)
	{
		uint32_t read_from_a, written_to_b, audible, silent;
		switch_bool_t ok;

		bug_b_callback_override = level_audio_bug;
		ok = measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=PCMU,rate=8000", DTX_PERIOD,
								0, LEVEL_BUG_FLAGS, SWITCH_FALSE, &read_from_a, &written_to_b);
		bug_b_callback_override = NULL;
		audible = switch_atomic_read(&audible_frames);
		silent = switch_atomic_read(&silent_frames);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "[bridge-dtx] written to leg B: %u audible, %u silent frames\n", audible, silent);
		fst_requires(ok);
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "leg B continuous");
		fst_requires(audible + silent >= DTX_PERIOD * 2);
		fst_xcheck(silent * 4 <= audible + silent, "comfort noise, not digital silence");
	}
	FST_TEST_END()

	/* a recording on leg A: its read path decodes the far end's frames with a copy of the read codec, and fills the empty
	 * slots from that copy */
	FST_TEST_BEGIN(test_native_dtx_transcoded_with_recording_on_leg_a_fills_comfort_noise_not_silence)
	{
		uint32_t read_from_a, written_to_b, audible, silent;
		switch_bool_t ok;

		bug_b_callback_override = level_audio_bug;
		ok = measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=PCMU,rate=8000", DTX_PERIOD,
								RECORD_BUG_FLAGS, LEVEL_BUG_FLAGS, SWITCH_FALSE, &read_from_a, &written_to_b);
		bug_b_callback_override = NULL;
		audible = switch_atomic_read(&audible_frames);
		silent = switch_atomic_read(&silent_frames);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "[bridge-dtx] written to leg B: %u audible, %u silent frames\n", audible, silent);
		fst_requires(ok);
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg A runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "leg B continuous");
		fst_requires(audible + silent >= DTX_PERIOD * 2);
		fst_xcheck(silent * 4 <= audible + silent, "comfort noise, not digital silence");
	}
	FST_TEST_END()

	/* bridge_accept_cng: the CNG is passed on to leg B as before, no comfort noise in its place */
	FST_TEST_BEGIN(test_native_dtx_transcoded_with_bridge_accept_cng_passes_cng)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,bridge_accept_cng=true,null_dtx_payload=" AMRWB_SID_BE,
										"null_codec=PCMU,rate=8000", DTX_PERIOD, 0, 0, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the frames received reach leg B as audio");
	}
	FST_TEST_END()

	/* same codec on both legs, a bug on leg B that replaces the audio: B re-encodes, so the pair is not passed
	 * through, and the empty slots are filled with the comfort noise */
	FST_TEST_BEGIN(test_native_dtx_same_codec_with_write_replace_bug_fills_comfort_noise)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,null_dtx_payload=" AMRWB_SID_BE, "null_codec=AMR-WB,rate=16000", DTX_PERIOD,
										0, SMBF_WRITE_REPLACE, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&write_replace_calls) > 0, "the write-replace bug on leg B runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "comfort noise keeps leg B continuous");
	}
	FST_TEST_END()

	/* bridge_accept_cng and a recording on leg B: leg A's read still fills the empty slots for B's bugs, as before */
	FST_TEST_BEGIN(test_native_dtx_with_bridge_accept_cng_and_recording_on_leg_b_keeps_read_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_cng("null_codec=AMR-WB,rate=16000,bridge_accept_cng=true,null_dtx_payload=" AMRWB_SID_BE,
										"null_codec=PCMU,rate=8000", DTX_PERIOD, 0, RECORD_BUG_FLAGS, SWITCH_FALSE, &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(switch_atomic_read(&record_calls) > 0, "the recording on leg B runs");
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "leg B's write path gets a frame every slot");
	}
	FST_TEST_END()

	/* no native DTX: fill is kept */
	FST_TEST_BEGIN(test_non_dtx_passthrough_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge("null_codec=L16,rate=8000", &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()
}
	/* same codec, but leg B's mode-set lacks leg A's mode: transcoded, and mod_amr's encoder sends no SIDs: fill is kept */
	FST_TEST_BEGIN(test_native_dtx_refused_passthrough_keeps_generated_fill_amr)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR,rate=8000,null_fmtp=mode-set=7", "null_codec=AMR,rate=8000,null_fmtp=mode-set=2", DTX_PERIOD,
									   &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* the same for AMR-WB, whose encoder relays the SIDs: no fill */
	FST_TEST_BEGIN(test_native_dtx_refused_passthrough_relaying_sids_forwards_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR-WB,rate=16000,null_fmtp=mode-set=8", "null_codec=AMR-WB,rate=16000,null_fmtp=mode-set=2", DTX_PERIOD,
									   &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

	/* leg B takes no SIDs: transcoded without them, fill is kept */
	FST_TEST_BEGIN(test_native_dtx_to_a_leg_without_sids_keeps_generated_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR-WB,rate=16000", "null_codec=AMR-WB,rate=16000,suppress_cng=true", DTX_PERIOD,
									   &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* framings differ: transcoded, mod_amr's encoder sends no SIDs: fill is kept */
	FST_TEST_BEGIN(test_native_dtx_framing_change_keeps_generated_fill_amr)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR,rate=8000,null_fmtp=octet-align=1", "null_codec=AMR,rate=8000,null_fmtp=octet-align=0", DTX_PERIOD,
									   &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_xcheck(written_to_b * 4 >= read_from_a * 3, "generated fill keeps leg B continuous");
	}
	FST_TEST_END()

	/* the same for AMR-WB, whose encoder relays the SIDs: no fill */
	FST_TEST_BEGIN(test_native_dtx_framing_change_relaying_sids_forwards_without_fill)
	{
		uint32_t read_from_a, written_to_b;

		fst_requires(measure_bridge_ex("null_codec=AMR-WB,rate=16000,null_fmtp=octet-align=1", "null_codec=AMR-WB,rate=16000,null_fmtp=octet-align=0", DTX_PERIOD,
									   &read_from_a, &written_to_b));
		fst_requires(read_from_a >= DTX_PERIOD * 2);
		fst_check(written_to_b > 0);
		fst_xcheck(written_to_b * DTX_PERIOD <= read_from_a * 2, "only the forwarded frames reach leg B, no generated fill");
	}
	FST_TEST_END()

FST_SUITE_END()
}
FST_CORE_END()
