/*
 * test_mod_avmd.c -- mod_avmd detection on a live loopback call
 *
 * A tone is played on the far leg of a loopback call while avmd runs on the near leg.
 * The test waits for the avmd::beep event of that call.
 */

#include <switch.h>
#include <test/switch_test.h>

/* the legacy profile with the settings Call Control sends for detect_beep */
#define AVMD_PROD_SETTINGS "detectors_lagged_n=1,detectors_n=48,require_continuous_streak=1,sample_n_to_skip=0," \
	"sample_n_continuous_streak=5,sample_n_continuous_streak_amp=2"

static char beep_uuid[SWITCH_UUID_FORMATTED_LENGTH + 1];
static switch_atomic_t beep_events;

static void beep_event_handler(switch_event_t *event)
{
	const char *uuid = switch_event_get_header(event, "Unique-ID");

	if (uuid && !strcmp(uuid, beep_uuid)) {
		switch_atomic_inc(&beep_events);
	}
}

static void api(const char *cmd, const char *arg, char *out, size_t outlen)
{
	switch_stream_handle_t stream = { 0 };

	SWITCH_STANDARD_STREAM(stream);
	switch_api_execute(cmd, arg, NULL, &stream);
	if (out) {
		switch_copy_string(out, stream.data ? (char *) stream.data : "", outlen);
	}
	switch_safe_free(stream.data);
}

/* avmd_start with settings on a loopback call, tone on the other leg; whether avmd reported a beep */
static switch_bool_t avmd_detects(const char *settings, const char *tone, int wait_ms)
{
	char out[256], arg[512], peer[64] = "";
	switch_uuid_t uuid;
	int waited;

	switch_uuid_get(&uuid);
	switch_uuid_format(beep_uuid, &uuid);
	switch_atomic_set(&beep_events, 0);

	switch_snprintf(arg, sizeof(arg), "{origination_uuid=%s}loopback/app=park &park", beep_uuid);
	api("originate", arg, out, sizeof(out));
	if (strncmp(out, "+OK", 3)) {
		return SWITCH_FALSE;
	}
	for (waited = 0; waited < 5000; waited += 100) {
		switch_snprintf(arg, sizeof(arg), "%s other_loopback_leg_uuid", beep_uuid);
		api("uuid_getvar", arg, peer, sizeof(peer));
		if (strlen(peer) >= 36) {
			break;
		}
		switch_yield(100000);
	}
	peer[36] = '\0';

	switch_snprintf(arg, sizeof(arg), "%s avmd_start::%s aleg", beep_uuid, settings);
	api("uuid_broadcast", arg, NULL, 0);
	switch_yield(500000);
	switch_snprintf(arg, sizeof(arg), "%s playback::%s both", peer, tone);
	api("uuid_broadcast", arg, NULL, 0);

	for (waited = 0; waited < wait_ms && !switch_atomic_read(&beep_events); waited += 50) {
		switch_yield(50000);
	}

	api("uuid_kill", beep_uuid, NULL, 0);
	switch_yield(200000);

	return switch_atomic_read(&beep_events) ? SWITCH_TRUE : SWITCH_FALSE;
}

FST_CORE_BEGIN(".")
{
	FST_SUITE_BEGIN(test_mod_avmd)
	{
		FST_SETUP_BEGIN()
		{
			fst_requires_module("mod_loopback");
			fst_requires_module("mod_commands");
			fst_requires_module("mod_dptools");
			fst_requires_module("mod_tone_stream");
			fst_requires_module("mod_avmd");
			fst_requires(switch_event_bind("test_mod_avmd", SWITCH_EVENT_CUSTOM, "avmd::beep", beep_event_handler, NULL) == SWITCH_STATUS_SUCCESS);
		}
		FST_SETUP_END()

		FST_TEARDOWN_BEGIN()
		{
			switch_event_unbind_callback(beep_event_handler);
		}
		FST_TEARDOWN_END()

		/* frequency only: the control */
		FST_TEST_BEGIN(frequency_mode_detects_a_1khz_tone)
		{
			fst_xcheck(avmd_detects("detection_mode=1," AVMD_PROD_SETTINGS, "tone_stream://%(1000,0,1000);loops=1", 3000),
					   "beep reported");
		}
		FST_TEST_END()

		/* amplitude and frequency (detection_mode=2), as Call Control runs it */
		FST_TEST_BEGIN(amplitude_and_frequency_mode_detects_a_1khz_tone)
		{
			fst_xcheck(avmd_detects("detection_mode=2," AVMD_PROD_SETTINGS, "tone_stream://%(1000,0,1000);loops=1", 3000),
					   "beep reported");
		}
		FST_TEST_END()

		FST_TEST_BEGIN(amplitude_and_frequency_mode_detects_a_440hz_voicemail_beep)
		{
			fst_xcheck(avmd_detects("detection_mode=2," AVMD_PROD_SETTINGS, "tone_stream://%(300,0,440);loops=1", 3000),
					   "beep reported");
		}
		FST_TEST_END()
	}
	FST_SUITE_END()
}
FST_CORE_END()
