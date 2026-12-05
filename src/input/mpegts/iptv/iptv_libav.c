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

typedef struct {
  const char *url;
  char *http_user_agent;
  iptv_mux_t *mux;
  int running;
  int pause;
  int64_t io_deadline;
  int io_timed_out;
  int http_input;
  int terminal_pending; /* protected by lock */
  int terminal_error;
  pthread_t thread;
  tvh_mutex_t lock;
  th_pipe_t pipe;
  AVFormatContext *ictx;
  AVFormatContext *octx;
  sbuf_t sbuf;
} iptv_libav_priv_t;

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

  if (buf_size > 0) {
    tvh_mutex_lock(&la->lock);
    if (la->sbuf.sb_ptr < 5*1024*1024) {
      while (atomic_get(&la->pause)) {
        if (!atomic_get(&la->running))
          goto fin;
        tvh_mutex_unlock(&la->lock);
        tvh_usleep(500000);
        tvh_mutex_lock(&la->lock);
      }
      sbuf_append(&la->sbuf, buf, buf_size);
      /* notify iptv layer that we have new data to read */
      if (write(la->pipe.wr, "", 1)) {};
    }
fin:
    tvh_mutex_unlock(&la->lock);
  }
  return 0;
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

/* The worker owns these fields. Only input operations are timed, not
 * output backpressure or deliberate pauses. */
static void
iptv_libav_io_begin(iptv_libav_priv_t *la)
{
  la->io_timed_out = 0;
  la->io_deadline = la->http_input ? av_gettime_relative() + 30000000LL : 0;
}

static int
iptv_libav_io_end(iptv_libav_priv_t *la, int ret)
{
  la->io_deadline = 0;
  if (ret < 0 && la->io_timed_out && atomic_get(&la->running))
    return AVERROR(ETIMEDOUT);
  return ret;
}

/*
 *
 */
static void *
iptv_libav_thread(void *aux)
{
  iptv_libav_priv_t *la = aux;
  AVStream *in_stream, *out_stream;
  AVPacket pkt;
  const AVCodec *codec;
  uint8_t *buf = NULL;
  AVDictionary *input_opts = NULL;
  int ret = AVERROR(ENOMEM), i;
  int trailer_ret;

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

  iptv_libav_io_begin(la);
  ret = avformat_open_input(&la->ictx, la->url, NULL, &input_opts);
  ret = iptv_libav_io_end(la, ret);
  av_dict_free(&input_opts);
  if (ret < 0) {
    tvherror(LS_IPTV, "libav: Could not open input: %s", av_err2str(ret));
    goto fail;
  }
  iptv_libav_io_begin(la);
  ret = avformat_find_stream_info(la->ictx, 0);
  ret = iptv_libav_io_end(la, ret);
  if (ret < 0) {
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

  ret = avformat_write_header(la->octx, NULL);
  if (ret < 0) {
    tvherror(LS_IPTV, "libav: Unable to write header");
    goto fail;
  }

  while (atomic_get(&la->running)) {
    iptv_libav_io_begin(la);
    ret = av_read_frame(la->ictx, &pkt);
    ret = iptv_libav_io_end(la, ret);
    if (ret < 0) {
      if (ret != AVERROR_EOF)
        tvherror(LS_IPTV, "libav: unable to read frame: %s", av_err2str(ret));
      break;
    }
    if (atomic_get(&la->running) == 0)
      goto unref;
    if ((pkt.dts != AV_NOPTS_VALUE && pkt.dts < 0) ||
        (pkt.pts != AV_NOPTS_VALUE && pkt.pts < 0))
      goto unref;
    in_stream  = la->ictx->streams[pkt.stream_index];
    out_stream = la->octx->streams[pkt.stream_index];
    /* copy packet */
    pkt.pts = av_rescale_q_rnd(pkt.pts, in_stream->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
    pkt.dts = av_rescale_q_rnd(pkt.dts, in_stream->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
    pkt.duration = av_rescale_q(pkt.duration, in_stream->time_base, out_stream->time_base);
    pkt.pos = -1;
    ret = av_interleaved_write_frame(la->octx, &pkt);
    if (ret < 0) {
      tvherror(LS_IPTV, "libav: Error muxing packet: %s", av_err2str(ret));
      break;
    }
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
    /* A full nonblocking pipe is already readable. */
    ssize_t written;
    do {
      written = write(la->pipe.wr, "", 1);
    } while (written < 0 && errno == EINTR);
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
  if (la->terminal_pending) {
    /* This is an observation, not a stop/restart request. The core will
     * continue processing any buffered transport data normally. */
    tvhinfo(LS_IPTV, "libav: terminal input event received: %s",
            av_err2str(la->terminal_error));
    la->terminal_pending = 0;
  }
  tvh_mutex_unlock(&la->lock);
  return ret;
}

static void
iptv_libav_pause ( iptv_input_t *mi, iptv_mux_t *im, int pause )
{
  iptv_libav_priv_t *la = im->im_opaque;

  if (la)
    atomic_set(&la->pause, pause);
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
    },
  };
  iptv_handler_register(ih, ARRAY_SIZE(ih));
}
