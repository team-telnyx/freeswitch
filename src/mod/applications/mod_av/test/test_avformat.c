/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2018, Anthony Minessale II <anthm@freeswitch.org>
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
 * Seven Du <seven@signalwire.com>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 *
 * test_avformat -- avformat tests
 *
 */

#include <test/switch_test.h>

#define SAMPLES 160

/* Accept the RTMP greeting but send no reply.  Both the listener and accepted
 * socket are nonblocking; all readiness waits share a bounded setup deadline.
 * The peer releases a stalled open after three seconds even when mod_av's
 * deadline is disabled.  No external routing behavior is involved. */
typedef struct {
	switch_memory_pool_t *pool;
	switch_socket_t *listener;
	switch_atomic_t stop;
	switch_bool_t greeting_received;
	switch_time_t released_at;
} stalled_rtmp_peer_t;

typedef struct {
	switch_status_t status;
	switch_time_t elapsed_ms;
	switch_time_t finished_at;
	switch_time_t released_at;
	switch_bool_t greeting_received;
} stalled_open_result_t;

static switch_bool_t stalled_peer_readable(stalled_rtmp_peer_t *peer, switch_socket_t *sock, switch_time_t deadline)
{
	switch_pollfd_t pollfd = { 0 };
	int32_t count;
	switch_status_t status;

	pollfd.desc_type = SWITCH_POLL_SOCKET;
	pollfd.desc.s = sock;
	pollfd.reqevents = SWITCH_POLLIN;
	while (!switch_atomic_read(&peer->stop) && switch_mono_micro_time_now() < deadline) {
		status = switch_poll(&pollfd, 1, &count, 100000);
		if (status == SWITCH_STATUS_SUCCESS) return SWITCH_TRUE;
		if (status != SWITCH_STATUS_TIMEOUT) return SWITCH_FALSE;
	}
	return SWITCH_FALSE;
}

static void *SWITCH_THREAD_FUNC stalled_rtmp_peer_run(switch_thread_t *thread, void *arg)
{
	stalled_rtmp_peer_t *peer = arg;
	switch_socket_t *client = NULL;
	switch_time_t deadline = switch_mono_micro_time_now() + 5000000;
	unsigned char greeting[1537]; /* RTMP C0 + C1 */
	switch_size_t received = 0, len;

	(void) thread;
	if (!stalled_peer_readable(peer, peer->listener, deadline) ||
		switch_socket_accept(&client, peer->listener, peer->pool) != SWITCH_STATUS_SUCCESS) goto done;
	if (switch_socket_timeout_set(client, 0) != SWITCH_STATUS_SUCCESS) goto done;

	while (received < sizeof(greeting)) {
		if (!stalled_peer_readable(peer, client, deadline)) goto done;
		len = sizeof(greeting) - received;
		if (switch_socket_recv(client, (char *) greeting + received, &len) != SWITCH_STATUS_SUCCESS || !len) goto done;
		received += len;
	}
	if (greeting[0] != 3) goto done;
	peer->greeting_received = SWITCH_TRUE;
	deadline = switch_mono_micro_time_now() + 3000000;
	while (!switch_atomic_read(&peer->stop)) {
		if (switch_mono_micro_time_now() >= deadline) {
			peer->released_at = switch_mono_micro_time_now();
			break;
		}
		switch_yield(10000);
	}

done:
	if (client) switch_socket_close(client);
	/* Do not leave a listening backlog behind if setup times out before accept:
	 * an unbounded client could otherwise connect after this worker exits. */
	switch_socket_close(peer->listener);
	peer->listener = NULL;
	return NULL;
}

/* Own every resource here, with no test assertions until after cleanup.  The
 * worker never waits on the caller: stop is checked at most 100ms apart, and
 * even without stop its setup/stall deadlines bound the work before join. */
static switch_bool_t open_stalled_rtmp(const char *options, switch_memory_pool_t *file_pool, stalled_open_result_t *result)
{
	stalled_rtmp_peer_t peer = { 0 };
	switch_thread_t *thread = NULL;
	switch_threadattr_t *attr;
	switch_sockaddr_t *addr;
	switch_file_handle_t fh = { 0 };
	switch_status_t thread_status;
	switch_bool_t started = SWITCH_FALSE;
	switch_time_t start;
	char url[256];

	memset(result, 0, sizeof(*result));
	if (switch_core_new_memory_pool(&peer.pool) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	if (switch_sockaddr_info_get(&addr, "127.0.0.1", SWITCH_INET, 0, 0, peer.pool) != SWITCH_STATUS_SUCCESS ||
		switch_socket_create(&peer.listener, SWITCH_INET, SOCK_STREAM, SWITCH_PROTO_TCP, peer.pool) != SWITCH_STATUS_SUCCESS ||
		switch_socket_bind(peer.listener, addr) != SWITCH_STATUS_SUCCESS ||
		switch_socket_listen(peer.listener, 1) != SWITCH_STATUS_SUCCESS ||
		switch_socket_timeout_set(peer.listener, 0) != SWITCH_STATUS_SUCCESS ||
		switch_socket_addr_get(&addr, SWITCH_FALSE, peer.listener) != SWITCH_STATUS_SUCCESS ||
		switch_threadattr_create(&attr, peer.pool) != SWITCH_STATUS_SUCCESS ||
		switch_threadattr_detach_set(attr, 0) != SWITCH_STATUS_SUCCESS) goto done;

	switch_snprintf(url, sizeof(url), "%srtmp://127.0.0.1:%u/live/stalled", options, (unsigned) switch_sockaddr_get_port(addr));
	if (switch_thread_create(&thread, attr, stalled_rtmp_peer_run, &peer, peer.pool) != SWITCH_STATUS_SUCCESS) goto done;
	started = SWITCH_TRUE;
	start = switch_mono_micro_time_now();
	result->status = switch_core_file_open(&fh, url, 1, 8000, SWITCH_FILE_FLAG_WRITE | SWITCH_FILE_DATA_SHORT, file_pool);
	result->finished_at = switch_mono_micro_time_now();
	result->elapsed_ms = (result->finished_at - start) / 1000;
	if (result->status == SWITCH_STATUS_SUCCESS) switch_core_file_close(&fh);

done:
	switch_atomic_set(&peer.stop, 1);
	if (started) {
		/* A failed join cannot safely release storage still owned by the worker. */
		switch_status_t join_status = switch_thread_join(&thread_status, thread);
		if (join_status != SWITCH_STATUS_SUCCESS) abort();
	}
	result->greeting_received = peer.greeting_received;
	result->released_at = peer.released_at;
	if (peer.listener) switch_socket_close(peer.listener);
	switch_core_destroy_memory_pool(&peer.pool);
	return started;
}

FST_CORE_BEGIN("conf")
{
	FST_MODULE_BEGIN(mod_av, mod_av_test)
	{
		FST_SETUP_BEGIN()
		{
			fst_requires_module("mod_av");
		}
		FST_SETUP_END()

		FST_TEST_BEGIN(avformat_test_colorspace_RGB)
		{
			char path[1024];
			switch_status_t status;
			switch_image_t *img = switch_img_alloc(NULL, SWITCH_IMG_FMT_I420, 1280, 720, 1);
			switch_file_handle_t fh = { 0 };
			uint8_t data[SAMPLES * 2] = { 0 };
			switch_frame_t frame = { 0 };
			switch_size_t len = SAMPLES;
			uint32_t flags = SWITCH_FILE_FLAG_WRITE | SWITCH_FILE_DATA_SHORT | SWITCH_FILE_FLAG_VIDEO;
			int i = 0;
			switch_image_t *ccimg;
			switch_rgb_color_t color = {0};

			fst_requires(img);

			sprintf(path, "%s%s%s%s", "{colorspace=0}", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../test_RGB.mp4");
			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_test_flag(&fh, SWITCH_FILE_OPEN));

			status = switch_core_file_write(&fh, data, &len);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "status: %d len: %d\n", status, (int)len);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			// fst_requires(len == SAMPLES);

			frame.img = img;
			status = switch_core_file_write_video(&fh, &frame);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			sprintf(path, "%s%s%s", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../cluecon.png");
			ccimg = switch_img_read_png(path, SWITCH_IMG_FMT_ARGB);
			fst_requires(ccimg);

			color.a = 255;

			for (i = 0; i < 30; i++) {
				len = SAMPLES;

				if (i == 10) {
					color.r = 255;
				} else if (i == 20) {
					color.r = 0;
					color.b = 255;
				}

				switch_img_fill(img, 0, 0, img->d_w, img->d_h, &color);
				switch_img_patch(img, ccimg, i * 10, i * 10);

				switch_core_file_write(&fh, data, &len);
				switch_core_file_write_video(&fh, &frame);
				switch_yield(100000);
			}

			switch_core_file_close(&fh);
			switch_img_free(&img);
			switch_img_free(&ccimg);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(avformat_test_colorspace_BT7)
		{
			char path[1024];
			switch_status_t status;
			switch_image_t *img = switch_img_alloc(NULL, SWITCH_IMG_FMT_I420, 1280, 720, 1);
			switch_file_handle_t fh = { 0 };
			uint8_t data[SAMPLES * 2] = { 0 };
			switch_frame_t frame = { 0 };
			switch_size_t len = SAMPLES;
			uint32_t flags = SWITCH_FILE_FLAG_WRITE | SWITCH_FILE_DATA_SHORT | SWITCH_FILE_FLAG_VIDEO;
			int i = 0;
			switch_rgb_color_t color = {0};
			switch_image_t *ccimg;

			fst_requires(img);

			sprintf(path, "%s%s%s%s", "{colorspace=1}", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../test_BT7.mp4");
			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_test_flag(&fh, SWITCH_FILE_OPEN));

			status = switch_core_file_write(&fh, data, &len);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "status: %d len: %d\n", status, (int)len);
			fst_check(status == SWITCH_STATUS_SUCCESS);
			// fst_requires(len == SAMPLES);

			frame.img = img;
			status = switch_core_file_write_video(&fh, &frame);
			fst_check(status == SWITCH_STATUS_SUCCESS);

			sprintf(path, "%s%s%s", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../cluecon.png");
			ccimg = switch_img_read_png(path, SWITCH_IMG_FMT_ARGB);
			fst_requires(ccimg);

			color.a = 255;

			for (i = 0; i < 30; i++) {
				len = SAMPLES;

				if (i == 10) {
					color.r = 255;
				} else if (i == 20) {
					color.r = 0;
					color.b = 255;
				}

				switch_img_fill(img, 0, 0, img->d_w, img->d_h, &color);
				switch_img_patch(img, ccimg, i * 10, i * 10);

				switch_core_file_write(&fh, data, &len);
				switch_core_file_write_video(&fh, &frame);
				switch_yield(100000);
			}

			switch_core_file_close(&fh);
			switch_img_free(&img);
			switch_img_free(&ccimg);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(avformat_test_play_no_decode)
		{
			char path[1024];
			switch_status_t status;
			switch_file_handle_t fh = { 0 };
			uint8_t data[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
			switch_frame_t frame = { 0 };
			switch_size_t len = SAMPLES;
			uint32_t flags = SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT | SWITCH_FILE_FLAG_VIDEO;
			int i = 0;

			sprintf(path, "{no_video_decode=true}%s%s%s", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../test_RGB.mp4");
			// switch_set_string(path, "{no_video_decode=true}/usr/local/freeswitch/storage/bingbing.mp4");
			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_test_flag(&fh, SWITCH_FILE_OPEN));
			frame.packet = data;
			frame.data = data + 12;
			frame.buflen = SWITCH_RECOMMENDED_BUFFER_SIZE;

			do {
				frame.datalen = SWITCH_RECOMMENDED_BUFFER_SIZE - 12;
				status = switch_core_file_read(&fh, data, &len);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "status: %d len: %d\n", status, (int)len);
				fst_check(frame.img == NULL);
				frame.datalen = SWITCH_RECOMMENDED_BUFFER_SIZE - 12;
				status = switch_core_file_read_video(&fh, &frame, 0);
				fst_check(frame.img == NULL);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "status: %d len: %d %02x\n", status, frame.datalen, *(uint8_t *)frame.data);
			} while (status == SWITCH_STATUS_MORE_DATA);

			switch_core_file_close(&fh);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(avformat_test_read_err)
		{
			char *path = "$$-non-exist-file.mp4";
			switch_status_t status;
			switch_file_handle_t fh = { 0 };
			uint32_t flags = SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT | SWITCH_FILE_FLAG_VIDEO;

			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_check(status == SWITCH_STATUS_GENERR);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(avformat_test_read_ok)
		{
			char path[1024];
			switch_status_t status;
			switch_file_handle_t fh = { 0 };
			uint8_t data[SAMPLES * 2] = { 0 };
			switch_frame_t frame = { 0 };
			switch_size_t len = SAMPLES;
			uint32_t flags = SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT | SWITCH_FILE_FLAG_VIDEO;

			frame.data = data;

			sprintf(path, "%s%s%s", SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../test_RGB.mp4");
			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_test_flag(&fh, SWITCH_FILE_OPEN));

			while (1) {
				status = switch_core_file_read(&fh, data, &len);
				if (status != SWITCH_STATUS_SUCCESS) break;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "read: %" SWITCH_SIZE_T_FMT "\n", len);
				// fst_check(len == SAMPLES);
				status = switch_core_file_read_video(&fh, &frame, SVR_FLUSH);

				if (status == SWITCH_STATUS_BREAK) {
					switch_yield(20000);
					continue;
				}

				if (status != SWITCH_STATUS_SUCCESS) {
					break;
				}

				switch_img_free(&frame.img);
				switch_yield(20000);
			}

			switch_core_file_close(&fh);
		}
		FST_TEST_END()

		/* The configured 1000ms budget must interrupt an established handshake,
		 * not pass because a remote address happens to reject the connection. */
		FST_TEST_BEGIN(avformat_network_connect_timeout_bounds_open)
		{
			stalled_open_result_t result;

			fst_requires(open_stalled_rtmp("", fst_pool, &result));
			fst_check(result.greeting_received);
			fst_check(result.status != SWITCH_STATUS_SUCCESS);
			fst_check(result.released_at == 0);
			fst_check(result.elapsed_ms >= 1000);
			fst_check(result.elapsed_ms < 2500);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "stalled open returned %d after %" SWITCH_INT64_T_FMT "ms\n", result.status, (int64_t) result.elapsed_ms);
		}
		FST_TEST_END()

		/* The network settings must not reach local files: a slow disk is not a stuck
		 * peer, and aborting a local write would damage a healthy recording. */
		FST_TEST_BEGIN(avformat_local_file_unaffected_by_network_timeouts)
		{
			char path[1024];
			switch_file_handle_t fh = { 0 };
			uint32_t flags = SWITCH_FILE_FLAG_WRITE | SWITCH_FILE_DATA_SHORT;
			uint8_t data[SAMPLES * 2] = { 0 };
			switch_size_t len = SAMPLES;
			switch_status_t status;
			int i;

			/* mod_av's own container rather than wav, which it does not register. */
			switch_snprintf(path, sizeof(path), "%s%s%s%s", "{av_record_audio_only=true}",
							SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, "../test_local_timeouts.mp4");

			status = switch_core_file_open(&fh, path, 1, 8000, flags, fst_pool);
			fst_requires(status == SWITCH_STATUS_SUCCESS);

			/* Paced so the run really does outlast the 1000ms network budget configured
			 * above; without the pacing these writes complete in microseconds and a
			 * budget wrongly applied here would never get the chance to expire. */
			for (i = 0; i < 60; i++) {
				len = SAMPLES;
				status = switch_core_file_write(&fh, data, &len);
				fst_check(status == SWITCH_STATUS_SUCCESS);

				if (status != SWITCH_STATUS_SUCCESS) {
					break;
				}

				switch_yield(20000);
			}

			switch_core_file_close(&fh);

			/* Deliberately no assertion on the resulting file being playable.  That
			 * would be the stronger check, but whether mod_av can produce a valid file
			 * here depends on which encoders the build has, and the sibling read tests
			 * already fail for that reason -- so such an assertion would report the
			 * build's codec set rather than anything about the timeouts. */
		}
		FST_TEST_END()

		/* The per-recording 300ms budget must expire before the configured 1000ms. */
		FST_TEST_BEGIN(avformat_session_connect_timeout_overrides_config)
		{
			stalled_open_result_t result;

			fst_requires(open_stalled_rtmp("{network_connect_timeout=300}", fst_pool, &result));
			fst_check(result.greeting_received);
			fst_check(result.status != SWITCH_STATUS_SUCCESS);
			fst_check(result.released_at == 0);
			fst_check(result.elapsed_ms >= 300);
			fst_check(result.elapsed_ms < 800);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "per-session 300ms budget returned %d after %" SWITCH_INT64_T_FMT "ms\n",
							  result.status, (int64_t) result.elapsed_ms);
		}
		FST_TEST_END()

		/* With resiliency off, open must outlast the configured budget and return
		 * only after the controlled peer closes, not an external network error. */
		FST_TEST_BEGIN(avformat_session_resiliency_off_disables_budget)
		{
			stalled_open_result_t result;

			fst_requires(open_stalled_rtmp("{network_resiliency=false}", fst_pool, &result));
			fst_check(result.greeting_received);
			fst_check(result.status != SWITCH_STATUS_SUCCESS);
			fst_check(result.released_at != 0);
			fst_check(result.finished_at >= result.released_at);
			fst_check(result.elapsed_ms >= 3000);
			fst_check(result.elapsed_ms < 6000);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "resiliency off returned %d after %" SWITCH_INT64_T_FMT "ms\n",
							  result.status, (int64_t) result.elapsed_ms);
		}
		FST_TEST_END()

		FST_TEARDOWN_BEGIN()
		{
		  //const char *err = NULL;
		  switch_sleep(1000000);
		  //fst_check(switch_loadable_module_unload_module(SWITCH_GLOBAL_dirs.mod_dir, (char *)"mod_av", SWITCH_TRUE, &err) == SWITCH_STATUS_SUCCESS);
		}
		FST_TEARDOWN_END()
	}
	FST_MODULE_END()
}
FST_CORE_END()
