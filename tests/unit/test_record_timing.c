/* Exercise timed, decoded PCM through the session reader, recorder and closed WAV. */
#include <switch.h>
#include <test/switch_test.h>
#include "private/switch_core_pvt.h"

enum scenario { START, OPEN_LOSS, LATE_LOSS, AFTER_FIRST, MIXED, TWICE, COINCIDENT, FORWARDED, FORWARDED_START, FORWARDED_LATE, FORWARDED_EARLY, COMBINED, LONG_STALL, RESYNC, RESYNC_LOSS, PACED, PACED_FORWARD, UNVERIFIED, RESET_CLOCK, CHANGE_SOURCE, OPEN_RESYNC, REPLACED, SYNC, NO_REFERENCE, PRIOR_LOSS, PRIOR_DELAY, PRIOR_FORWARD,
	PRIOR_COLD, PRIOR_CLOCK, PRIOR_SOURCE, PRIOR_ELAPSED };
static switch_endpoint_interface_t *endpoint;

struct source {
	switch_frame_t frame;
	int16_t audio[320];
};

static switch_status_t read_audio(switch_core_session_t *session, switch_frame_t **out, switch_io_flag_t flags, int stream)
{
	struct source *src = switch_core_session_get_private(session);
	*out = &src->frame;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t load_source(switch_loadable_module_interface_t **mod, switch_memory_pool_t *pool)
{
	static switch_io_routines_t io = { 0 };
	static switch_state_handler_table_t handlers = { 0 };
	io.read_frame = read_audio;
	*mod = switch_loadable_module_create_module_interface(pool, "mod_timing_source");
	endpoint = switch_loadable_module_create_interface(*mod, SWITCH_ENDPOINT_INTERFACE);
	endpoint->interface_name = "timing_source";
	endpoint->io_routines = &io;
	endpoint->state_handler = &handlers;
	return SWITCH_STATUS_SUCCESS;
}

static switch_bool_t replace_audio(switch_media_bug_t *bug, void *data, switch_abc_type_t type)
{
	if (type == SWITCH_ABC_TYPE_READ_REPLACE) {
		switch_frame_t *frame = switch_core_media_bug_get_read_replace_frame(bug);
		unsigned i;
		for (i = 0; i < frame->datalen / 2; i++) ((int16_t *) frame->data)[i] = 9000;
	}
	return SWITCH_TRUE;
}

/* Exercise the session history with deterministic read times and phase.
 * After one missing interval, only six more regular reads precede attachment. */
static void prior_gap(switch_core_session_t *session, switch_timer_t *timer, enum scenario mode, unsigned *seq, unsigned *tick)
{
	unsigned i, last = mode == PRIOR_DELAY ? 20 : 15;
	switch_time_t start = switch_mono_micro_time_now() - last * 20000;
	for (i = mode == PRIOR_COLD ? 1 : 0; i <= last; i++) {
		uint32_t flags = i == 8 || i > 15 ? SFF_CNG : SFF_RAW_RTP;
		uint32_t source = mode == PRIOR_SOURCE && i < 8 ? 8 : 7;
		uint32_t steps = i;
		switch_time_t now = start + i * 20000;
		if (mode == PRIOR_CLOCK && i < 8) steps++;
		if (mode == PRIOR_ELAPSED && i < 8) now -= 20000;
		timer->samplecount = *tick + i * 320;
		switch_core_session_record_epoch_update(session, flags, *tick + steps * 320, source,
											   *seq + i + (mode == PRIOR_FORWARD && i < 8), now, 1);
	}
	*seq += 15;
	*tick = timer->samplecount;
}

struct busy_start {
	switch_core_session_t *session;
	switch_timer_t *timer;
	enum scenario mode;
	unsigned *seq, *tick;
	switch_atomic_t ready, done;
	int expired;
};

/* Publish on the reader thread and keep its codec lock through startup.
 * Bound the hold so a blocking snapshot fails rather than hanging the suite. */
static void *SWITCH_THREAD_FUNC hold_reader(switch_thread_t *thread, void *arg)
{
	struct busy_start *ctx = arg;
	unsigned i;
	if (switch_mutex_trylock(ctx->session->codec_read_mutex) != SWITCH_STATUS_SUCCESS) return NULL;
	if (ctx->mode != NO_REFERENCE) prior_gap(ctx->session, ctx->timer, ctx->mode, ctx->seq, ctx->tick);
	switch_atomic_inc(&ctx->ready);
	for (i = 0; i < 1000 && !switch_atomic_read(&ctx->done); i++) switch_yield(500);
	ctx->expired = !switch_atomic_read(&ctx->done);
	switch_mutex_unlock(ctx->session->codec_read_mutex);
	return NULL;
}

static int check_window(enum scenario mode, int concurrent)
{
	switch_core_session_t *session = switch_core_session_request(endpoint, SWITCH_CALL_DIRECTION_INBOUND, SOF_NO_LIMITS, NULL);
	switch_memory_pool_t *pool;
	switch_channel_t *channel;
	switch_media_handle_t *mh;
	switch_media_bug_t *bug = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_rtp_t *rtp = NULL;
	switch_timer_t *timer;
	switch_port_t port;
	switch_codec_t codec = { 0 };
	switch_file_handle_t file = { 0 };
	struct source src = { 0 };
	const char *error = NULL, *path;
	unsigned i, j, seq = 100, tick = 32000;
	int recording = 0, ok = 0;
	int16_t expected[230], pcm[640];
	unsigned count = 0, forwarded_gaps = 0;
	int clock_case = mode >= RESYNC && mode <= CHANGE_SOURCE;
	int bursts = mode == COINCIDENT || mode == FORWARDED || mode == COMBINED;
	int opening = mode == PRIOR_DELAY || mode == LATE_LOSS || mode == AFTER_FIRST || mode == FORWARDED_LATE || mode == FORWARDED_EARLY;
	unsigned delayed_start = mode == FORWARDED_EARLY ? 6 : 5;

	if (!session) return 0;
	pool = switch_core_session_get_pool(session);
	channel = switch_core_session_get_channel(session);
	path = switch_core_session_sprintf(session, "%s%s%s.wav", SWITCH_GLOBAL_dirs.temp_dir, SWITCH_PATH_SEPARATOR,
									 switch_core_session_get_uuid(session));
	switch_core_session_set_private(session, &src);
	if (switch_core_codec_init(&codec, "L16", NULL, NULL, 16000, 20, 1, SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
							   NULL, pool) != SWITCH_STATUS_SUCCESS) goto done;
	switch_core_session_set_read_codec(session, &codec);
	switch_core_session_set_write_codec(session, &codec);
	switch_channel_set_name(channel, "timing_source/test");
	switch_channel_set_caller_profile(channel, switch_caller_profile_new(pool, "test", "default", "test", "1000",
									"127.0.0.1", NULL, NULL, NULL, "test", "default", "2000"));
	switch_channel_set_state(channel, CS_EXECUTE);
	switch_channel_mark_answered(channel);
	if (switch_media_handle_create(&mh, session, switch_core_session_alloc(session, sizeof(switch_core_media_params_t))) !=
		SWITCH_STATUS_SUCCESS) goto done;
	flags[SWITCH_RTP_FLAG_USE_TIMER] = 1;
	if (!(port = switch_rtp_request_port("127.0.0.1"))) goto done;
	rtp = switch_rtp_new("127.0.0.1", port, "127.0.0.1", 9000, 96, 320, 20000, flags, "soft", &error, pool);
	if (!rtp || !(timer = switch_rtp_get_media_timer(rtp))) goto done;
	switch_core_media_set_rtp_session(session, SWITCH_MEDIA_TYPE_AUDIO, rtp);
	if (mode == REPLACED && switch_core_media_bug_add(session, "mix", NULL, replace_audio, NULL, 0,
													 SMBF_READ_REPLACE, &bug) != SWITCH_STATUS_SUCCESS) goto done;
	switch_channel_set_variable(channel, "RECORD_CORRECT_TIMING", "true");
	switch_channel_set_variable(channel, "RECORD_STEREO", "true");
	switch_channel_set_variable(channel, "RECORD_READ_ONLY", "true");
	switch_channel_set_variable(channel, "RECORD_USE_THREAD", mode == SYNC ? "false" : "true");

	if (concurrent) {
		struct busy_start ctx = { 0 };
		switch_threadattr_t *attr = NULL;
		switch_thread_t *reader = NULL;
		switch_status_t status;
		ctx.session = session;
		ctx.timer = timer;
		ctx.mode = mode;
		ctx.seq = &seq;
		ctx.tick = &tick;
		if (switch_threadattr_create(&attr, pool) != SWITCH_STATUS_SUCCESS) goto done;
		switch_threadattr_detach_set(attr, 0);
		switch_threadattr_stacksize_set(attr, SWITCH_THREAD_STACKSIZE);
		if (switch_thread_create(&reader, attr, hold_reader, &ctx, pool) != SWITCH_STATUS_SUCCESS) goto done;
		for (i = 0; i < 1000 && !switch_atomic_read(&ctx.ready); i++) switch_yield(100);
		if (switch_atomic_read(&ctx.ready)) {
			if (switch_mutex_trylock(session->codec_read_mutex) == SWITCH_STATUS_SUCCESS) {
				switch_mutex_unlock(session->codec_read_mutex);
			} else {
				recording = switch_ivr_record_session_event(session, path, 0, NULL, NULL) == SWITCH_STATUS_SUCCESS;
			}
		}
		switch_atomic_inc(&ctx.done);
		/* Do not release the session or stack context with a live reader. */
		if (switch_thread_join(&status, reader) != SWITCH_STATUS_SUCCESS) abort();
		if (!recording || ctx.expired) goto done;
	} else if (mode >= PRIOR_LOSS) {
		prior_gap(session, timer, mode, &seq, &tick);
	} else if (mode != NO_REFERENCE) {
		struct record_epoch *e = &session->record_epoch;
		e->ready = 8;
		e->step = 320;
		e->ts = tick;
		e->seq = seq;
		e->ssrc = 7;
		e->timer = timer;
		e->phase = 255;
		e->fill = mode == OPEN_RESYNC ? 15 : mode == REPLACED || mode == SYNC || opening ? 5 : 0;
		e->last = switch_mono_micro_time_now() - 20000 * e->fill;
	}
	if (!recording && switch_ivr_record_session_event(session, path, 0, NULL, NULL) != SWITCH_STATUS_SUCCESS) goto done;
	recording = 1;
	/* Move the first real loss through the recording boundary and
	 * verify that repeated gaps reserve separate concealment intervals. */
	for (i = 0; i < (mode == LONG_STALL ? 230 : mode == OPEN_RESYNC ? 44 : bursts ? 77 : 32); i++) {
		int anchor = mode == MIXED || mode == TWICE || bursts || clock_case;
		int delayed = mode != REPLACED && mode != SYNC;
		unsigned resume = 10 + anchor;
		unsigned last_gap = resume + (mode == AFTER_FIRST || mode == TWICE);
		unsigned losses = mode == START || mode >= NO_REFERENCE ? 0 : (mode == TWICE ? 2 : 1);
		int gap = delayed && i >= (unsigned)anchor && i < (opening ? delayed_start : resume);
		int catchup = delayed && i > last_gap && i <= last_gap + 10 - losses;
		int lost = delayed && losses && (i == last_gap || (mode == TWICE && i == resume));
		int16_t sample = 1000 + i;
		switch_frame_t *out;
		if (bursts) {
			/* Six same-tick reads; four single losses or two double losses. */
			catchup = i >= 21 && (i - 21) % 11 == 0;
			lost = catchup && i <= (mode == COMBINED ? 32 : 54);
		}
		if (mode == LONG_STALL) {
			/* A 380 ms stall followed by one catch-up per eleven reads. */
			gap = i > 0 && i < 20;
			catchup = i >= 31 && (i - 31) % 11 == 0;
			lost = 0;
		}
		if (mode == FORWARDED_EARLY) {
			lost = i == 7;
			catchup = i > 10 && i <= 20;
		}
		if (mode == PACED_FORWARD) {
			/* A paced forward sync must not consume the earlier fill. */
			gap = i == 1;
			lost = catchup = 0;
			if (i == 15) {
				switch_yield(20000);
				timer->last_samplecount = tick + 320;
			}
		} else if (clock_case) {
			/* Two unpaced reads per resync. The first pair moves the clock
			 * back one interval; the second moves it forward one. */
			gap = i >= 1 && i <= (mode == RESYNC_LOSS ? 5 : 4);
			catchup = i == 15 || i == 16 || i == 26 || i == 27;
			lost = mode == RESYNC_LOSS && i == 15;
			if (i == 15) {
				if (mode == PACED) switch_yield(20000);
				tick -= mode == RESET_CLOCK ? 3200 : 320;
			}
			if (i == 26) tick += 320;
			if (catchup && mode != UNVERIFIED) timer->last_samplecount = tick;
		}
		if (mode == OPEN_RESYNC) {
			/* Five fill reads, fifteen excluded packets, then eligible speech. */
			gap = i < 5;
			lost = 0;
			catchup = i == 14 || i == 15 || i == 18 || i == 19 || (i >= 22 && i < 38);
			if (i == 14) tick -= 320;
			if (i == 18) tick += 320;
			if (catchup) timer->last_samplecount = tick;
		}
		if (lost) seq += mode == COMBINED ? 2 : 1;
		if (!gap) seq++;
		if (!catchup) tick += 320;
		timer->samplecount = tick;
		memset(&src.frame, 0, sizeof(src.frame));
		src.frame.codec = &codec;
		src.frame.rate = 16000;
		src.frame.channels = 1;
		src.frame.samples = 320;
		src.frame.flags = gap ? SFF_CNG : SFF_RAW_RTP;
		src.frame.timestamp = seq * 320;
		/* A forwarder may regenerate contiguous sequence numbers while
		 * retaining the timestamps of the surviving media. */
		if (lost && mode >= FORWARDED && mode <= COMBINED) forwarded_gaps++;
		src.frame.seq = seq - forwarded_gaps;
		src.frame.ssrc = mode == CHANGE_SOURCE && i >= 15 ? 8 : 7;
		src.frame.data = src.audio;
		src.frame.buflen = src.frame.datalen = sizeof(src.audio);
		for (j = 0; j < 320; j++) src.audio[j] = gap ? -1 : sample;
		if (switch_core_session_read_frame(session, &out, SWITCH_IO_FLAG_NONE, 0) != SWITCH_STATUS_SUCCESS) goto done;
		if (mode == OPEN_RESYNC && i < 20) continue;
		if (opening && i >= delayed_start && i < 10) continue;
		if (lost && mode == COMBINED) expected[count++] = -1;
		if (lost) expected[count++] = -1;
		if (!gap) expected[count++] = mode == REPLACED ? 9000 : sample;
		else if ((clock_case && mode >= PACED) || mode == NO_REFERENCE || mode >= PRIOR_COLD) expected[count++] = -1;
	}
	recording = 0;
	if (switch_ivr_stop_record_session(session, path) != SWITCH_STATUS_SUCCESS) goto done;
	if (switch_core_file_open(&file, path, 2, 16000, SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT, NULL) != SWITCH_STATUS_SUCCESS) goto done;
	for (i = 0; i <= count; i++) {
		switch_size_t samples = 320;
		switch_status_t status = switch_core_file_read(&file, pcm, &samples);
		if (i == count) {
			ok = !samples;
			break;
		}
		if (status != SWITCH_STATUS_SUCCESS || samples != 320) break;
		for (j = 0; j < 320; j++) if (pcm[2*j] != expected[i] || pcm[2*j+1]) break;
		if (j != 320) break;
	}
	switch_core_file_close(&file);
done:
	if (recording) switch_ivr_stop_record_session(session, path);
	if (bug) switch_core_media_bug_remove(session, &bug);
	if (rtp) {
		switch_core_media_set_rtp_session(session, SWITCH_MEDIA_TYPE_AUDIO, NULL);
		switch_rtp_destroy(&rtp);
	}
	if (switch_core_codec_ready(&codec)) switch_core_codec_destroy(&codec);
	switch_file_remove(path, pool);
	switch_core_session_destroy(&session);
	return ok;
}

static int check_recording(enum scenario mode)
{
	return check_window(mode, 0);
}

FST_CORE_BEGIN("./conf_async")
{
	FST_SUITE_BEGIN(record_timing)
	{
		FST_SETUP_BEGIN()
		{
			const char *err = NULL;
			switch_loadable_module_load_module("", "mod_sndfile", SWITCH_TRUE, &err);
			switch_loadable_module_build_dynamic("mod_timing_source", load_source, NULL, NULL, SWITCH_FALSE);
		}
		FST_SETUP_END()
		FST_TEARDOWN_BEGIN() {} FST_TEARDOWN_END()
		FST_TEST_BEGIN(recording_windows)
		{
			fst_check(check_recording(START));
			fst_check(check_recording(OPEN_LOSS));
			fst_check(check_recording(LATE_LOSS));
			fst_check(check_recording(AFTER_FIRST));
			fst_check(check_recording(MIXED));
			fst_check(check_recording(TWICE));
			fst_check(check_recording(COINCIDENT));
			fst_check(check_recording(FORWARDED));
			fst_check(check_recording(FORWARDED_START));
			fst_check(check_recording(FORWARDED_LATE));
			fst_check(check_recording(FORWARDED_EARLY));
			fst_check(check_recording(COMBINED));
			fst_check(check_recording(LONG_STALL));
			fst_check(check_recording(RESYNC));
			fst_check(check_recording(RESYNC_LOSS));
			fst_check(check_recording(OPEN_RESYNC));
			fst_check(check_recording(PACED));
			fst_check(check_recording(PACED_FORWARD));
			fst_check(check_recording(UNVERIFIED));
			fst_check(check_recording(RESET_CLOCK));
			fst_check(check_recording(CHANGE_SOURCE));
			fst_check(check_recording(REPLACED));
			fst_check(check_recording(SYNC));
			fst_check(check_recording(NO_REFERENCE));
			fst_check(check_recording(PRIOR_LOSS));
			fst_check(check_recording(PRIOR_DELAY));
			fst_check(check_recording(PRIOR_FORWARD));
			fst_check(check_recording(PRIOR_COLD));
			fst_check(check_recording(PRIOR_CLOCK));
			fst_check(check_recording(PRIOR_SOURCE));
			fst_check(check_recording(PRIOR_ELAPSED));
			fst_check(check_window(PRIOR_LOSS, 1));
			fst_check(check_window(PRIOR_DELAY, 1));
			fst_check(check_window(NO_REFERENCE, 1));
		}
		FST_TEST_END()
	}
	FST_SUITE_END()
}
FST_CORE_END()
