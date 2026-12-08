/*
 *  IPTV - libav handler
 *
 *  Copyright (C) 2017 Jaroslav Kysela
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "tvheadend.h"
#include "config.h"
#include "iptv_private.h"
#include "libav.h"

#include <fcntl.h>
#include <signal.h>
#include <libavutil/time.h>

#if LIBAVCODEC_VERSION_MAJOR > 58
#include <libavcodec/avcodec.h>
#endif

#define WRITE_BUFFER_SIZE (188*500)
#define LIBAV_QUEUE_LIMIT (5*1024*1024)

typedef struct {
  const char *url;
  char *http_user_agent;
  iptv_mux_t *mux;
  int running;
  int pause;
  int64_t io_deadline;
  int io_timed_out; /* sticky until the session ends */
  int http_input;
  int input_waiting; /* atomic: input operation or retry, not output backpressure */
  int64_t last_input_us; /* atomic: last successful upstream packet */
  int nested_http_error;
  int (*original_io_open)(AVFormatContext *, AVIOContext **, const char *, int, AVDictionary **);
  int64_t timeline_end_us; /* worker-owned, AV_NOPTS_VALUE until media */
  uint8_t ts_cc[8192]; /* last emitted payload CC + 1, zero means unseen */
  uint8_t ts_partial[188];
  unsigned ts_partial_len;
  int terminal_pending; /* protected by lock */
  int terminal_error;
  int recovery_boundary; /* protected by lock; worker waits for acknowledgement */
  int recovery_first_data; /* consumer-owned under lock */
  pthread_t thread;
  tvh_mutex_t lock;
  th_pipe_t pipe;
  AVFormatContext *ictx;
  AVFormatContext *octx;
  sbuf_t sbuf;
} iptv_libav_priv_t;

static void iptv_libav_wake(iptv_libav_priv_t *la);

/* The MPEG-TS muxer is recreated on reconnect. Keep wire continuity
 * counters across those generations, without changing payload bytes. */
static void
iptv_libav_ts_append(iptv_libav_priv_t *la, const uint8_t *buf, int size)
{
  unsigned n, pid, afc, cc;
  uint8_t *p = la->ts_partial;

  while (size > 0) {
    n = MIN((unsigned)size, 188 - la->ts_partial_len);
    memcpy(p + la->ts_partial_len, buf, n);
    la->ts_partial_len += n;
    buf += n;
    size -= n;
    if (la->ts_partial_len != 188)
      continue;
    if (p[0] == 0x47) {
      pid = ((p[1] & 0x1f) << 8) | p[2];
      afc = (p[3] >> 4) & 3;
      if (pid != 8191 && afc != 0) {
        cc = p[3] & 15;
        if (la->ts_cc[pid])
          cc = (la->ts_cc[pid] - 1 + !!(afc & 1)) & 15;
        p[3] = (p[3] & 0xf0) | cc;
        if (afc & 1)
          la->ts_cc[pid] = cc + 1;
      }
    }
    sbuf_append(&la->sbuf, p, 188);
    la->ts_partial_len = 0;
  }
}

/*
 *
 */
#if LIBAVFORMAT_VERSION_MAJOR > 60
static int
iptv_libav_write_packet(void *opaque, const uint8_t *buf, int buf_size)
#else
static int
iptv_libav_write_packet(void *opaque, uint8_t *buf, int buf_size)
#endif
{
  iptv_libav_priv_t *la = opaque;

  int waited = 0;

  if (buf_size <= 0)
    return 0;
  if (buf_size > LIBAV_QUEUE_LIMIT - 188)
    return AVERROR(EINVAL);

  tvh_mutex_lock(&la->lock);
  while (atomic_get(&la->running) &&
         (atomic_get(&la->pause) ||
          la->sbuf.sb_ptr > LIBAV_QUEUE_LIMIT - buf_size - 188)) {
    if (!waited && la->sbuf.sb_ptr > LIBAV_QUEUE_LIMIT - buf_size - 188) {
      tvhdebug(LS_IPTV, "libav: output queue full, waiting for consumer");
      waited = 1;
    }
    /* Never wait with the buffer mutex held. The consumer must be able
     * to drain the queue, and stop must be able to join this worker. */
    tvh_mutex_unlock(&la->lock);
    tvh_usleep(20000);
    tvh_mutex_lock(&la->lock);
  }
  if (!atomic_get(&la->running)) {
    tvh_mutex_unlock(&la->lock);
    return AVERROR_EXIT;
  }
  iptv_libav_ts_append(la, buf, buf_size);
  iptv_libav_wake(la);
  tvh_mutex_unlock(&la->lock);
  return buf_size;
}

/*
 *
 */
static int
iptv_libav_interrupt_callback(void *opaque)
{
  iptv_libav_priv_t *la = opaque;

  if (!atomic_get(&la->running))
    return 1;
  if (la->io_deadline && av_gettime_relative() >= la->io_deadline) {
    la->io_timed_out = 1;
    return 1;
  }
  return 0;
}

/* Preserve the actual error from nested HTTP opens. HLS can turn a
 * failed playlist reload into EOF in its public packet reader. Delegate
 * to FFmpeg's original callback to preserve its protocol/options policy. */
static int
iptv_libav_io_open(AVFormatContext *ctx, AVIOContext **pb,
                   const char *url, int flags, AVDictionary **opts)
{
  iptv_libav_priv_t *la = ctx->opaque;
  int ret = la->original_io_open(ctx, pb, url, flags, opts);

  if (!strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8))
    la->nested_http_error = ret < 0 ? ret : 0;
  return ret;
}

/* The worker owns these fields. Only input operations are timed, not
 * output backpressure or deliberate pauses. */
static void
iptv_libav_io_begin(iptv_libav_priv_t *la)
{
  la->io_deadline = la->http_input ? av_gettime_relative() + 30000000LL : 0;
}

static int
iptv_libav_io_end(iptv_libav_priv_t *la, int ret)
{
  la->io_deadline = 0;
  /* FFmpeg can return buffered packets after the interrupt callback
   * fires, then report AVERROR_EXIT on a subsequent read. Preserve
   * the timeout reason across those successful reads. */
  if (ret < 0 && la->io_timed_out && atomic_get(&la->running) &&
      (ret == AVERROR_EXIT || ret == AVERROR_EOF ||
       ret == AVERROR(EIO) || ret == AVERROR(ETIMEDOUT)))
    return AVERROR(ETIMEDOUT);
  return ret;
}

/*
 *
 */
static int
iptv_libav_session(iptv_libav_priv_t *la, int *stable, int *input_error)
{
  AVStream *in_stream, *out_stream;
  AVPacket pkt;
  const AVCodec *codec;
  uint8_t *buf = NULL;
  AVDictionary *input_opts = NULL;
  int ret = AVERROR(ENOMEM), i;
  int trailer_ret;
  int64_t first_packet = 0;
  int64_t offset_us = 0, timestamp_us, end_us, duration_us;
  int64_t previous_end = la->timeline_end_us;
  int offset_set = previous_end == AV_NOPTS_VALUE;
  int video_index = -1, waiting_keyframe = 0;

  *stable = 0;
  *input_error = 0;
  la->io_timed_out = 0;
  la->nested_http_error = 0;
  atomic_set_s64(&la->last_input_us, 0);
  atomic_set(&la->input_waiting, 1);

  buf = av_malloc(WRITE_BUFFER_SIZE);
  if (buf == NULL)
    goto fail;

  /* Use the configured HTTP client identity for HTTP(S) inputs. */
  if (la->http_user_agent) {
    ret = av_dict_set(&input_opts, "user_agent",
                      la->http_user_agent, 0);
    if (ret < 0)
      goto fail;
  }

  /* Allow cancellation while opening the input, not only after it opens. */
  la->ictx = avformat_alloc_context();
  if (la->ictx == NULL) {
    ret = AVERROR(ENOMEM);
    goto fail;
  }
  la->ictx->interrupt_callback.callback = iptv_libav_interrupt_callback;
  la->ictx->interrupt_callback.opaque = la;
  if (la->http_input && la->ictx->io_open) {
    la->original_io_open = la->ictx->io_open;
    la->ictx->opaque = la;
    la->ictx->io_open = iptv_libav_io_open;
  }

  iptv_libav_io_begin(la);
  ret = avformat_open_input(&la->ictx, la->url, NULL, &input_opts);
  ret = iptv_libav_io_end(la, ret);
  av_dict_free(&input_opts);
  if (ret < 0) {
    *input_error = 1;
    tvherror(LS_IPTV, "libav: Could not open input: %s", av_err2str(ret));
    goto fail;
  }
  iptv_libav_io_begin(la);
  ret = avformat_find_stream_info(la->ictx, 0);
  ret = iptv_libav_io_end(la, ret);
  if (ret < 0) {
    *input_error = 1;
    tvherror(LS_IPTV, "libav: Unable to find stream info: %s", av_err2str(ret));
    goto fail;
  }

  ret = avformat_alloc_output_context2(&la->octx, NULL, "mpegts", NULL);
  if (ret < 0 || la->octx == NULL) {
    if (ret >= 0)
      ret = AVERROR(ENOMEM);
    goto fail;
  }
  la->octx->pb = avio_alloc_context(buf, WRITE_BUFFER_SIZE, AVIO_FLAG_WRITE,
                                    la, NULL, iptv_libav_write_packet, NULL);
  if (la->octx->pb == NULL) {
    ret = AVERROR(ENOMEM);
    goto fail;
  }
  buf = NULL; /* The AVIO context now owns the buffer. */
  la->octx->interrupt_callback.callback = iptv_libav_interrupt_callback;
  la->octx->interrupt_callback.opaque = la;

  for (i = 0; i < la->ictx->nb_streams; i++) {
    in_stream = la->ictx->streams[i];
    if (video_index < 0 && in_stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      video_index = i;
    codec = avcodec_find_encoder(in_stream->codecpar->codec_id);
    out_stream = avformat_new_stream(la->octx, codec);
    if (out_stream == NULL) {
      ret = AVERROR(ENOMEM);
      tvherror(LS_IPTV, "libav: Failed allocating output stream");
      goto fail;
    }
    ret = avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar);
    if (ret < 0) {
      tvherror(LS_IPTV, "libav: Failed to copy context from input to output stream codec context: %s", av_err2str(ret));
      goto fail;
    }
    out_stream->codecpar->codec_tag = 0;
  }

  /* Disable per-generation timestamp shifting: the worker applies a
   * common audio/video offset on recovery. Keep MPEG-TS muxer delay. */
  la->octx->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
  ret = avformat_write_header(la->octx, NULL);
  if (ret < 0) {
    tvherror(LS_IPTV, "libav: Unable to write header");
    goto fail;
  }

  /* A fresh live session can also begin in the middle of a GOP. */
  waiting_keyframe = video_index >= 0 && (la->http_input || !offset_set);
  while (atomic_get(&la->running)) {
    atomic_set(&la->input_waiting, 1);
    iptv_libav_io_begin(la);
    ret = av_read_frame(la->ictx, &pkt);
    ret = iptv_libav_io_end(la, ret);
    if (ret == AVERROR_EOF && la->nested_http_error < 0 &&
        la->ictx->iformat && !strcmp(la->ictx->iformat->name, "hls") &&
        la->ictx->duration == AV_NOPTS_VALUE) {
      ret = la->nested_http_error;
      tvhinfo(LS_IPTV, "libav: HLS EOF after HTTP open failure: %s", av_err2str(ret));
    }
    if (ret < 0) {
      *input_error = ret != AVERROR_EOF;
      if (ret != AVERROR_EOF)
        tvherror(LS_IPTV, "libav: unable to read frame: %s", av_err2str(ret));
      break;
    }
    atomic_set_s64(&la->last_input_us, av_gettime_relative());
    atomic_set(&la->input_waiting, 0);
    if (atomic_get(&la->running) == 0)
      goto unref;
    if ((pkt.dts != AV_NOPTS_VALUE && pkt.dts < 0) ||
        (pkt.pts != AV_NOPTS_VALUE && pkt.pts < 0))
      goto unref;
    /* Some demuxers discover additional streams after the initial probe.
     * Never index the fixed output stream array with a late stream. */
    if (pkt.stream_index < 0 ||
        (unsigned)pkt.stream_index >= la->ictx->nb_streams ||
        (unsigned)pkt.stream_index >= la->octx->nb_streams)
      goto unref;
    in_stream  = la->ictx->streams[pkt.stream_index];
    out_stream = la->octx->streams[pkt.stream_index];
    /* A damaged final PES or a non-keyframe at the new session start
     * must not contaminate the recovered decoder state. */
    if (pkt.flags & AV_PKT_FLAG_CORRUPT)
      goto unref;
    if (waiting_keyframe) {
      if (pkt.stream_index != video_index || !(pkt.flags & AV_PKT_FLAG_KEY))
        goto unref;
    }
    timestamp_us = pkt.dts != AV_NOPTS_VALUE ?
      av_rescale_q(pkt.dts, in_stream->time_base, AV_TIME_BASE_Q) :
      pkt.pts != AV_NOPTS_VALUE ?
      av_rescale_q(pkt.pts, in_stream->time_base, AV_TIME_BASE_Q) : AV_NOPTS_VALUE;
    if (!offset_set) {
      if (timestamp_us == AV_NOPTS_VALUE)
        goto unref;
      /* One common offset preserves the relative audio/video timing.
       * Leave a small margin for interleaving around the first video DTS. */
      offset_us = previous_end + 250000 - timestamp_us;
      offset_set = 1;
      tvhinfo(LS_IPTV, "libav: recovery timestamp offset %"PRId64" us", offset_us);
    }
    waiting_keyframe = 0;
    duration_us = av_rescale_q(pkt.duration, in_stream->time_base, AV_TIME_BASE_Q);
    end_us = timestamp_us == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
      timestamp_us + offset_us + MAX(duration_us, 0);
    /* copy packet */
    pkt.pts = av_rescale_q_rnd(pkt.pts, in_stream->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
    pkt.dts = av_rescale_q_rnd(pkt.dts, in_stream->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
    pkt.duration = av_rescale_q(pkt.duration, in_stream->time_base, out_stream->time_base);
    if (offset_us) {
      int64_t shift = av_rescale_q(offset_us, AV_TIME_BASE_Q, out_stream->time_base);
      if (pkt.pts != AV_NOPTS_VALUE)
        pkt.pts += shift;
      if (pkt.dts != AV_NOPTS_VALUE)
        pkt.dts += shift;
    }
    pkt.pos = -1;
    ret = av_interleaved_write_frame(la->octx, &pkt);
    if (ret < 0) {
      tvherror(LS_IPTV, "libav: Error muxing packet: %s", av_err2str(ret));
      break;
    }
    if (end_us != AV_NOPTS_VALUE &&
        (la->timeline_end_us == AV_NOPTS_VALUE || end_us > la->timeline_end_us))
      la->timeline_end_us = end_us;
    if (!first_packet)
      first_packet = av_gettime_relative();
    else if (av_gettime_relative() - first_packet >= 60000000LL)
      *stable = 1;
unref:
    av_packet_unref(&pkt);
  }
  trailer_ret = av_write_trailer(la->octx);
  if ((ret >= 0 || ret == AVERROR_EOF) && trailer_ret < 0)
    ret = trailer_ret;

fail:
  av_dict_free(&input_opts);
  if (la->octx && la->octx->pb) {
    av_freep(&la->octx->pb->buffer);
    avio_context_free(&la->octx->pb);
  }
  av_free(buf);
  /* Close the upstream session even if subscribers have not yet stopped. */
  avformat_close_input(&la->ictx);
  avformat_free_context(la->octx);
  la->octx = NULL;
  /* Never join a partial TS packet to the next muxer generation. */
  la->ts_partial_len = 0;
  return ret;
}

/* Do not replay finite content on EOF or retry authentication failures. */
static int
iptv_libav_retryable(int ret)
{
  /* The caller checks running and input_error before retrying.
   * An input-side EXIT with demand still active is recoverable. */
  return ret == AVERROR_EXIT ||
         ret == AVERROR(ETIMEDOUT) || ret == AVERROR(EIO) ||
         ret == AVERROR(ECONNRESET) || ret == AVERROR(ECONNREFUSED) ||
         ret == AVERROR(ECONNABORTED) || ret == AVERROR(EPIPE) ||
         ret == AVERROR(ENETDOWN) || ret == AVERROR(ENETUNREACH) ||
         ret == AVERROR(EHOSTUNREACH) || ret == AVERROR_HTTP_SERVER_ERROR;
}

static void
iptv_libav_wake(iptv_libav_priv_t *la)
{
  ssize_t written;
  do {
    written = write(la->pipe.wr, "", 1);
  } while (written < 0 && errno == EINTR);
  /* EAGAIN means the pipe is already readable. */
}

static void *
iptv_libav_thread(void *aux)
{
  iptv_libav_priv_t *la = aux;
  static const unsigned delays[] = { 0, 2, 5, 10, 20, 30 };
  unsigned attempt = 0, delay;
  int ret = AVERROR_EXIT, stable, pending, input_error;
  int64_t until;

  while (atomic_get(&la->running)) {
    ret = iptv_libav_session(la, &stable, &input_error);
    if (!atomic_get(&la->running) || !la->http_input || !input_error ||
        !iptv_libav_retryable(ret))
      break;
    atomic_set_s64(&la->last_input_us, 0);
    atomic_set(&la->input_waiting, 1);
    if (stable)
      attempt = 0;
    delay = delays[attempt];
    if (attempt < ARRAY_SIZE(delays) - 1)
      attempt++;
    tvhinfo(LS_IPTV, "libav: transient input failure: %s; retry delay %u s",
            av_err2str(ret), delay);

    /* The old session is closed. Let the consumer drain its data and
     * acknowledge the boundary before a new session can produce bytes. */
    tvh_mutex_lock(&la->lock);
    la->recovery_boundary = 1;
    iptv_libav_wake(la);
    tvh_mutex_unlock(&la->lock);
    do {
      tvh_mutex_lock(&la->lock);
      pending = la->recovery_boundary;
      tvh_mutex_unlock(&la->lock);
      if (pending && atomic_get(&la->running))
        tvh_usleep(100000);
    } while (pending && atomic_get(&la->running));

    until = av_gettime_relative() + (int64_t)delay * 1000000;
    while (atomic_get(&la->running) && av_gettime_relative() < until)
      tvh_usleep(100000);
  }

  atomic_set(&la->input_waiting, 0);
  if (!atomic_get(&la->running))
    tvhdebug(LS_IPTV, "libav: input worker cancelled");
  else if (ret == AVERROR_EOF)
    tvhinfo(LS_IPTV, "libav: input worker reached EOF");
  else if (ret < 0)
    tvherror(LS_IPTV, "libav: input worker ended: %s", av_err2str(ret));
  /* Wake the input consumer without returning a negative read result:
   * the shared IPTV poll thread currently exits on such a result. */
  tvh_mutex_lock(&la->lock);
  if (atomic_get(&la->running)) {
    la->terminal_error = ret < 0 ? ret : AVERROR(EIO);
    la->terminal_pending = 1;
    iptv_libav_wake(la);
  }
  tvh_mutex_unlock(&la->lock);
  return NULL;
}

/*
 * Start new thread
 */
static int
iptv_libav_start
  ( iptv_input_t *mi, iptv_mux_t *im, const char *raw, const url_t *url )
{
  iptv_libav_priv_t *la = calloc(1, sizeof(*la));

  assert(raw);
  if (la == NULL)
    return SM_CODE_TUNING_FAILED;
  if (strncmp(raw, "libav:", 6) == 0)
    raw += 6;

  la->http_input = !strncasecmp(raw, "http://", 7) ||
                   !strncasecmp(raw, "https://", 8);
  if (la->http_input && config.http_user_agent && config.http_user_agent[0]) {
    la->http_user_agent = strdup(config.http_user_agent);
    if (la->http_user_agent == NULL) {
      free(la);
      return SM_CODE_TUNING_FAILED;
    }
  }

  if (tvh_mutex_init(&la->lock, NULL))
    goto fail;
  la->timeline_end_us = AV_NOPTS_VALUE;
  la->url = raw;
  la->mux = im;
  if (tvh_pipe(O_NONBLOCK, &la->pipe))
    goto fail_mutex;
  /* The IPTV poll layer treats descriptor zero as invalid. */
  if (la->pipe.rd == 0) {
    tvh_pipe_close(&la->pipe);
    goto fail_mutex;
  }
  im->mm_iptv_fd = la->pipe.rd;
  if (iptv_input_fd_started(mi, im))
    goto fail_pipe;
  atomic_set(&la->running, 1);
  atomic_set(&la->input_waiting, 1);
  atomic_set(&la->pause, 0);
  sbuf_init(&la->sbuf);
  im->im_opaque = la;
  if (tvh_thread_create(&la->thread, NULL, iptv_libav_thread, la, "libavinput")) {
    im->im_opaque = NULL;
    atomic_set(&la->running, 0);
    sbuf_free(&la->sbuf);
    goto fail_pipe;
  }
  if (raw[0])
    iptv_input_mux_started(mi, im, 1);
  return 0;

fail_pipe:
  /* Registration failure may already have closed the read descriptor. */
  iptv_input_close_fds(mi, im);
  close(la->pipe.wr);
fail_mutex:
  tvh_mutex_destroy(&la->lock);
fail:
  free(la->http_user_agent);
  free(la);
  return SM_CODE_TUNING_FAILED;
}

static void
iptv_libav_stop
  ( iptv_input_t *mi, iptv_mux_t *im )
{
  iptv_libav_priv_t *la = im->im_opaque;

  if (la == NULL)
    return;
  atomic_set(&la->running, 0);
  im->im_opaque = NULL;
  tvh_thread_kill(la->thread, SIGUSR1);
  pthread_join(la->thread, NULL);
  /* Close only the write end. The read end is im->mm_iptv_fd, which
   * iptv_input_close_fds() removes from the poll set and closes. */
  close(la->pipe.wr);
  /* The joined worker has released its FFmpeg contexts. */
  sbuf_free(&la->sbuf);
  tvh_mutex_destroy(&la->lock);
  free(la->http_user_agent);
  free(la);
}

static ssize_t
iptv_libav_read ( iptv_input_t *mi, iptv_mux_t *im )
{
  iptv_libav_priv_t *la = im->im_opaque;
  char buf[8192];
  ssize_t ret;

  if (la == NULL)
    return 0;
  tvh_mutex_lock(&la->lock);
  ret = la->sbuf.sb_ptr;
  sbuf_append_from_sbuf(&im->mm_iptv_buffer, &la->sbuf);
  sbuf_reset(&la->sbuf, WRITE_BUFFER_SIZE * 2);
  if (read(la->pipe.rd, buf, sizeof(buf))) {};
  if (la->recovery_boundary) {
    /* Called with iptv_lock held, so PCR state and input buffer are
     * exclusively owned by this consumer. Flush the old generation. */
    iptv_input_recv_flush(im);
    im->im_pcr = PTS_UNSET;
    im->im_pcr_pid = MPEGTS_PID_NONE;
    im->im_pcr_start = im->im_pcr_end = 0;
    atomic_set(&la->pause, 0);
    la->recovery_first_data = 1;
    la->recovery_boundary = 0;
  } else if (la->recovery_first_data && im->mm_iptv_buffer.sb_ptr >= 5*188) {
    /* Reset continuity tracking on the first new generation of TS. */
    iptv_input_recv_flush(im);
    la->recovery_first_data = 0;
    tvhinfo(LS_IPTV, "libav: recovery data received");
  }
  if (la->terminal_pending) {
    int reason = (la->terminal_error == AVERROR_HTTP_UNAUTHORIZED ||
                  la->terminal_error == AVERROR_HTTP_FORBIDDEN) ?
                 SM_CODE_SOURCE_ACCESS : SM_CODE_NO_INPUT;
    tvhinfo(LS_IPTV, "libav: terminal input event received: %s",
            av_err2str(la->terminal_error));
    /* Never report success to a scheduled DVR on premature EOF. */
    iptv_input_terminal(mi, im, reason);
    la->terminal_pending = 0;
    ret = 0;
  }
  tvh_mutex_unlock(&la->lock);
  return ret;
}

static void
iptv_libav_pause ( iptv_input_t *mi, iptv_mux_t *im, int pause )
{
  iptv_libav_priv_t *la = im->im_opaque;

  if (la) {
    atomic_set(&la->pause, pause);
    /* A pause can leave data in the core buffer after the last pipe
     * notification. Revisit it even if no more upstream data arrives. */
    if (!pause)
      iptv_libav_wake(la);
  }
}

/* Only a live HTTP input worker waiting for upstream data can extend
 * the service timeout. Healthy input feeding an invalid service and
 * output backpressure must not disable the native timeout. */
static int
iptv_libav_defer_input_timeout(iptv_mux_t *im)
{
  iptv_libav_priv_t *la = im->im_opaque;
  int64_t last;

  if (!la || !la->http_input || !atomic_get(&la->running) ||
      !atomic_get(&la->input_waiting))
    return 0;
  last = atomic_get_s64(&la->last_input_us);
  return !last || av_gettime_relative() - last >= 5000000LL;
}

/*
 * Initialise libav handler
 */
void
iptv_libav_init ( void )
{
  static iptv_handler_t ih[] = {
    {
      .scheme = "libav",
      .buffer_limit = 5000,
      .start  = iptv_libav_start,
      .stop   = iptv_libav_stop,
      .read   = iptv_libav_read,
      .pause  = iptv_libav_pause,
      .defer_input_timeout = iptv_libav_defer_input_timeout,
    },
  };
  iptv_handler_register(ih, ARRAY_SIZE(ih));
}
