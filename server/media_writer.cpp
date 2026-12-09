/*
 * Copyright 2010-2019 Bluecherry, LLC
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "media_writer.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <limits.h>
#include <assert.h>
#include <string>

extern "C" {
#include <libavutil/mathematics.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

/* Consecutive synthesized packets before a dts stall demotes from
 * Warning to a one-time Info plus Debug (issue #768 follow-up). */
#define BC_DTS_STALL_DEMOTE_PACKETS 300

#include "bc-server.h"
#include "lavf_device.h"

static void bc_avlog(int val, const char *msg)
{
	char err[512] = { 0 };
	av_strerror(val, err, sizeof(err));
	bc_log(Error, "%s: %s", msg, err);
}

/* One frame step in the stream's time-base units, from its frame rate
 * (30fps default when the stream names none). Shared by every path
 * that synthesizes a replacement dts. */
static int64_t mux_frame_increment(AVStream *stream, int stream_index,
				   bool *rate_warned)
{
	int64_t frame_increment;

	if (stream->avg_frame_rate.num && stream->avg_frame_rate.den) {
		frame_increment = av_rescale_q(1, (AVRational){stream->avg_frame_rate.den, stream->avg_frame_rate.num}, stream->time_base);
	} else if (stream->r_frame_rate.num && stream->r_frame_rate.den) {
		frame_increment = av_rescale_q(1, (AVRational){stream->r_frame_rate.den, stream->r_frame_rate.num}, stream->time_base);
	} else {
		frame_increment = av_rescale_q(1, (AVRational){1, 30}, stream->time_base);
		if (!*rate_warned) {
			bc_log(Warning, "No frame rate information available for stream %d, using default 30fps", stream_index);
			*rate_warned = true;
		}
	}

	return frame_increment;
}

/* Audio codecs that are decoded and re-encoded to AAC for MP4 */
static bool audio_needs_transcode(enum AVCodecID codec_id)
{
	return codec_id == AV_CODEC_ID_PCM_MULAW || codec_id == AV_CODEC_ID_PCM_ALAW;
}

// Audio stream compatibility validation function
static bool is_audio_stream_compatible(const stream_properties::audio_properties &audio_props)
{
	enum AVCodecID codec_id = audio_props.codec_id;
	int channels = audio_props.channels;
	int sample_rate = audio_props.sample_rate;
	
	/* G.711 is not stream-copyable into MP4 (movenc rejects it), so it is
	 * transcoded to AAC for any channel count and sample rate (issue #760).
	 * Only reject parameters the transcoder cannot use. */
	if (audio_needs_transcode(codec_id) && (channels <= 0 || sample_rate <= 0)) {
		bc_log(Warning, "Discarding audio stream: %s with invalid parameters (%d channels, %d Hz)",
			avcodec_get_name(codec_id), channels, sample_rate);
		return false;
	}

	// Check if codec is supported
	switch (codec_id) {
		case AV_CODEC_ID_PCM_S16LE:
		case AV_CODEC_ID_PCM_S16BE:
		case AV_CODEC_ID_PCM_ALAW:
		case AV_CODEC_ID_PCM_MULAW:
		case AV_CODEC_ID_AAC:
		case AV_CODEC_ID_ADPCM_G726:
		case AV_CODEC_ID_ADPCM_G726LE:
		case AV_CODEC_ID_MP3:
		case AV_CODEC_ID_G723_1:
		case AV_CODEC_ID_G729:
		case AV_CODEC_ID_GSM:
		case AV_CODEC_ID_AC3:
			return true;
		default:
			bc_log(Warning, "Audio codec not supported: %s, recording video only", avcodec_get_name(codec_id));
			return false;
	}
}

///////////////////////////////////////////////////////////////
// S.K. >> Implementation of separated media writer
///////////////////////////////////////////////////////////////

media_writer::media_writer():
	last_mux_dts{AV_NOPTS_VALUE, AV_NOPTS_VALUE},
	frame_rate_warned{false, false},
	timestamp_gap_warned{false, false},
	last_timestamp_warning{0, 0}
{
}

media_writer::~media_writer()
{
	close();
}

bool media_writer::write_packet(const stream_packet &pkt)
{
	AVStream *stream = 0;
	AVPacket opkt;
	int re;

	if (pkt.type == AVMEDIA_TYPE_AUDIO) stream = audio_st;
	else if (pkt.type == AVMEDIA_TYPE_VIDEO) stream = video_st;
	else bc_log(Debug, "write_packet: ignoring unexpected packet: pkt.type %d, dts %" PRId64 ", pts %" PRId64 ", size %d",
		pkt.type, pkt.dts, pkt.pts, pkt.size);

	if (!stream) return true;
	if (pkt.type == AVMEDIA_TYPE_AUDIO && audio_transcode_active)
		return audio_transcode_packet(pkt);
	av_init_packet(&opkt);

	opkt.flags        = pkt.flags;
	opkt.pts          = av_rescale_q_rnd(pkt.pts, AV_TIME_BASE_Q, stream->time_base, (enum AVRounding)(AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX));
	opkt.dts          = av_rescale_q_rnd(pkt.dts, AV_TIME_BASE_Q, stream->time_base, (enum AVRounding)(AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX));
	opkt.data         = const_cast<uint8_t*>(pkt.data());
	opkt.size         = pkt.size;
	opkt.stream_index = stream->index;

	// CRITICAL SAFETY CHECK: Validate stream index and context
	if (!out_ctx || opkt.stream_index < 0 || opkt.stream_index >= out_ctx->nb_streams || 
	    !out_ctx->streams[opkt.stream_index]) {
		bc_log(Error, "Invalid stream context: out_ctx=%p, stream_index=%d, nb_streams=%d", 
		       out_ctx, opkt.stream_index, out_ctx ? out_ctx->nb_streams : -1);
		return false;
	}

	/* Fix non-increasing timestamps */
	static_assert(AVMEDIA_TYPE_VIDEO == 0);
	static_assert(AVMEDIA_TYPE_AUDIO == 1);
	int64_t &last_mux_dts = this->last_mux_dts[pkt.type];
	bool update_last_mux_dts = true;
	if (opkt.dts == AV_NOPTS_VALUE) {
		/* A missing dts must never reach libavformat: its interleave
		 * queue cannot order such packets and grows without bound
		 * (RAM exhaustion, issue #768). Synthesize from the last
		 * muxed dts; only a first-ever NOPTS packet passes through. */
		if (last_mux_dts != AV_NOPTS_VALUE) {
			AVStream *stream = out_ctx->streams[opkt.stream_index];
			opkt.dts = last_mux_dts +
				mux_frame_increment(stream, opkt.stream_index,
						    &frame_rate_warned[pkt.type]);
		} else {
			time_t now = time(nullptr);
			if (now - last_timestamp_warning[pkt.type] >= 30) {
				bc_log(Info, "Got bad dts=NOPTS on stream %d with no reference timestamp, passing to libavformat to handle",
					opkt.stream_index);
				last_timestamp_warning[pkt.type] = now;
			}
			update_last_mux_dts = false;
		}
	} else if (last_mux_dts == AV_NOPTS_VALUE) {
		// First packet ever. Initialize last_mux_dts and move on.
		dts_stall_streak[pkt.type] = 0;
	} else if (last_mux_dts < opkt.dts) {
		// Monotonically increasing timestamps. This is normal.
		if (dts_stall_streak[pkt.type] > BC_DTS_STALL_DEMOTE_PACKETS) {
			bc_log(Info, "dts recovered on stream %d after %d synthesized packets",
				opkt.stream_index, dts_stall_streak[pkt.type]);
		}
		dts_stall_streak[pkt.type] = 0;

		// Get the tolerated gap from configuration, default to 2 seconds
		int tolerated_gap_seconds = 2;
		AVStream *current_stream = out_ctx->streams[opkt.stream_index];
		if (current_stream && current_stream->codecpar && 
		    current_stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
			// For video streams, check if it's VBR
			AVCodecParameters *codecpar = current_stream->codecpar;
			if (codecpar->bit_rate == 0) {  // VBR is indicated by bit_rate = 0
				// For VBR cameras, use a more lenient gap tolerance
				// Based on typical I-frame intervals and network conditions
				tolerated_gap_seconds = 3;  // More lenient for VBR
			} else {
				// For CBR cameras, use a tighter gap tolerance
				// CBR should have more consistent timing
				tolerated_gap_seconds = 1;  // Tighter for CBR
			}
		}

		int64_t delta_dts = opkt.dts - last_mux_dts;
		if (delta_dts > tolerated_gap_seconds * AV_TIME_BASE) {
			// Only log warning once per stream to prevent spam
			if (!timestamp_gap_warned[pkt.type]) {
				bc_log(Warning, "Large timestamp gap of %d seconds (%d tolerated), dts=%" PRId64 " while last was %" PRId64 " on stream %d, continuing recording", 
					(int)(delta_dts / AV_TIME_BASE), tolerated_gap_seconds, opkt.dts, last_mux_dts, opkt.stream_index);
				timestamp_gap_warned[pkt.type] = true;
			}
			
			// For CBR streams, be more conservative about timestamp adjustment
			// Only adjust if the gap is extremely large (more than 5 seconds)
			bool should_adjust = true;
			if (current_stream && current_stream->codecpar && 
			    current_stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
				AVCodecParameters *codecpar = current_stream->codecpar;
				if (codecpar->bit_rate != 0) {  // CBR stream
					// Only adjust CBR timestamps if gap is very large
					should_adjust = (delta_dts > 5 * AV_TIME_BASE);
				}
			}
			
			if (should_adjust) {
				AVStream *stream = out_ctx->streams[opkt.stream_index];
				int64_t frame_increment;
				
				frame_increment = mux_frame_increment(stream,
					opkt.stream_index, &frame_rate_warned[pkt.type]);
				
				// Adjust the timestamp to maintain continuity
				opkt.dts = last_mux_dts + frame_increment;
				if (opkt.pts != AV_NOPTS_VALUE) {
					opkt.pts = opkt.dts;
				}
			}
		}
	} else {
		// In this clause we're dealing with incorrect timestamp received from the source.
		if (last_mux_dts >= opkt.dts) {
			dts_stall_streak[pkt.type]++;
			time_t now = time(nullptr);
			if (dts_stall_streak[pkt.type] <= BC_DTS_STALL_DEMOTE_PACKETS) {
				// Rate limit warnings to prevent log spam (max once per 30 seconds per stream)
				if (now - last_timestamp_warning[pkt.type] >= 30) {
					bc_log(Warning, "Got out-of-order dts=%" PRId64 " while last was %" PRId64 " on stream %d, adjusting timestamp",
						opkt.dts, last_mux_dts, opkt.stream_index);
					last_timestamp_warning[pkt.type] = now;
				}
			} else if (dts_stall_streak[pkt.type] == BC_DTS_STALL_DEMOTE_PACKETS + 1) {
				/* Source clock stalled: every packet needs
				 * synthesis and the gap can never close, so say
				 * so once and drop to debug level (issue #768). */
				bc_log(Info, "dts stall on stream %d: synthesizing timestamps until source recovers (%d packets adjusted)",
					opkt.stream_index, dts_stall_streak[pkt.type]);
			} else if (now - last_timestamp_warning[pkt.type] >= 30) {
				bc_log(Debug, "dts stall continues on stream %d: got dts=%" PRId64 " while last was %" PRId64,
					opkt.stream_index, opkt.dts, last_mux_dts);
				last_timestamp_warning[pkt.type] = now;
			}

			AVStream *stream = out_ctx->streams[opkt.stream_index];
			int64_t frame_increment;
			
			frame_increment = mux_frame_increment(stream,
				opkt.stream_index, &frame_rate_warned[pkt.type]);
			
			// Adjust the timestamp to maintain continuity
			opkt.dts = last_mux_dts + frame_increment;
			if (opkt.pts != AV_NOPTS_VALUE) {
				opkt.pts = opkt.dts;
			}
		} else {
			// This should not happen, but handle gracefully if it does
			bc_log(Error, "Unexpected timestamp condition: last_mux_dts=%" PRId64 " < opkt.dts=%" PRId64 " on stream %d", 
				last_mux_dts, opkt.dts, opkt.stream_index);
			// Continue with the packet as-is to avoid dropping frames
		}
	}

	/* A missing pts stalls the muxer the same way a missing dts does;
	 * track the (now valid) dts. When dts itself is still NOPTS
	 * (first-ever packet), pts passes through as before. */
	if (opkt.pts == AV_NOPTS_VALUE)
		opkt.pts = opkt.dts;

	// SAFE DEBUG LOGGING: Add null pointer checks before accessing stream properties
	AVStream *debug_stream = out_ctx->streams[opkt.stream_index];
	if (debug_stream) {
		bc_log(Debug, "av_interleaved_write_frame: dts=%" PRId64 " pts=%" PRId64 " tb=%d/%d s_i=%d k=%d",
			opkt.dts, opkt.pts, debug_stream->time_base.num,
			debug_stream->time_base.den, opkt.stream_index,
			!!(opkt.flags & AV_PKT_FLAG_KEY));
	} else {
		bc_log(Error, "av_interleaved_write_frame: NULL stream at index %d", opkt.stream_index);
		return false;
	}

	// Enhanced safety check for invalid timestamps before writing
	if (opkt.dts != AV_NOPTS_VALUE) {
		if (opkt.dts < 0) {
			bc_log(Warning, "Negative DTS detected (%" PRId64 "), setting to 0", opkt.dts);
			opkt.dts = 0;
		} else if (opkt.dts > INT64_MAX / 2) {
			bc_log(Warning, "Extremely large DTS detected (%" PRId64 "), setting to 0", opkt.dts);
			opkt.dts = 0;
		}
	}
	if (opkt.pts != AV_NOPTS_VALUE) {
		if (opkt.pts < 0) {
			bc_log(Warning, "Negative PTS detected (%" PRId64 "), setting to 0", opkt.pts);
			opkt.pts = 0;
		} else if (opkt.pts > INT64_MAX / 2) {
			bc_log(Warning, "Extremely large PTS detected (%" PRId64 "), setting to 0", opkt.pts);
			opkt.pts = 0;
		}
	}

	auto last_mux_dts_uncommitted = opkt.dts; // opkt.dts is lost as av_interleaved_write_frame() frees opkt
	re = av_interleaved_write_frame(out_ctx, &opkt);
	if (re < 0)
	{
		if (re == AVERROR(EINVAL)) {
			bc_log(Error, "Error writing frame to recording. Likely timestamping problem.");
			// Try to recover by resetting the timestamp tracking
			last_mux_dts = AV_NOPTS_VALUE;
		} else {
			// SAFE ERROR HANDLING: Add null pointer checks before accessing stream properties
			char err_buf[256];
			av_strerror(re, err_buf, sizeof(err_buf));
			const char *codec_name = "unknown";
			if (stream && stream->codecpar) {
				codec_name = avcodec_get_name(stream->codecpar->codec_id);
			}
			bc_log(Error, "Error writing %s frame to recording: %s (codec: %s, stream: %d)", 
				pkt.type == AVMEDIA_TYPE_VIDEO ? "video" : "audio",
				err_buf, codec_name, opkt.stream_index);
		}
		update_last_mux_dts = false;
		return false;
	}
	if (update_last_mux_dts) {
		last_mux_dts = last_mux_dts_uncommitted;
	}

	return true;
}

/* Encoder sample format: FLTP when offered, else the first supported one */
static enum AVSampleFormat audio_pick_sample_fmt(const AVCodec *enc)
{
	const enum AVSampleFormat *fmts = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
	const void *cfg = NULL;
	if (avcodec_get_supported_config(NULL, enc, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &cfg, NULL) >= 0)
		fmts = static_cast<const enum AVSampleFormat *>(cfg);
#else
	fmts = enc->sample_fmts;
#endif
	if (!fmts || fmts[0] == AV_SAMPLE_FMT_NONE)
		return AV_SAMPLE_FMT_FLTP;
	for (const enum AVSampleFormat *f = fmts; *f != AV_SAMPLE_FMT_NONE; f++)
		if (*f == AV_SAMPLE_FMT_FLTP)
			return *f;
	return fmts[0];
}

/* Encoder sample rate: the input rate when supported, else the nearest one */
static int audio_pick_sample_rate(const AVCodec *enc, int rate)
{
	const int *rates = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
	const void *cfg = NULL;
	if (avcodec_get_supported_config(NULL, enc, AV_CODEC_CONFIG_SAMPLE_RATE, 0, &cfg, NULL) >= 0)
		rates = static_cast<const int *>(cfg);
#else
	rates = enc->supported_samplerates;
#endif
	if (!rates || !rates[0])
		return rate;

	int best = rates[0];
	for (const int *r = rates; *r; r++) {
		if (*r == rate)
			return rate;
		if (abs(*r - rate) < abs(best - rate))
			best = *r;
	}
	return best;
}

void media_writer::audio_transcode_free()
{
	if (atc.fifo)
		av_audio_fifo_free(atc.fifo);
	swr_free(&atc.swr);
	avcodec_free_context(&atc.dec);
	avcodec_free_context(&atc.enc);
	av_frame_free(&atc.dec_frame);
	av_frame_free(&atc.enc_frame);
	av_packet_free(&atc.pkt);
	atc = audio_transcode();
	audio_transcode_active = false;
	audio_frames_fed = false;
}

/* Sets up G.711 decoder -> resampler -> FIFO -> AAC encoder. Must run before
 * the audio stream is created; on failure everything is freed again and the
 * caller records video only. */
int media_writer::audio_transcode_init(const stream_properties::audio_properties &audio)
{
	auto fail = [&](int err) {
		char buf[128];
		av_strerror(err, buf, sizeof(buf));
		bc_log(Warning, "Audio transcode initialization failed: %s (%d)", buf, err);
		audio_transcode_free();
		return err;
	};
	const AVCodec *dec = avcodec_find_decoder(audio.codec_id);
	const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
	int ret;

	if (!dec)
		return fail(AVERROR_DECODER_NOT_FOUND);
	if (!enc)
		return fail(AVERROR_ENCODER_NOT_FOUND);
	if (!out_ctx)
		return fail(AVERROR(EINVAL));

	atc.dec = avcodec_alloc_context3(dec);
	atc.enc = avcodec_alloc_context3(enc);
	atc.dec_frame = av_frame_alloc();
	atc.enc_frame = av_frame_alloc();
	atc.pkt = av_packet_alloc();
	if (!atc.dec || !atc.enc || !atc.dec_frame || !atc.enc_frame || !atc.pkt)
		return fail(AVERROR(ENOMEM));

	audio.apply(atc.dec);
	if (atc.dec->ch_layout.nb_channels <= 0)
		av_channel_layout_default(&atc.dec->ch_layout, audio.channels);
	if ((ret = avcodec_open2(atc.dec, dec, NULL)) < 0)
		return fail(ret);

	const int channels = atc.dec->ch_layout.nb_channels;
	atc.enc->sample_fmt = audio_pick_sample_fmt(enc);
	atc.enc->sample_rate = audio_pick_sample_rate(enc, atc.dec->sample_rate);
	if ((ret = av_channel_layout_copy(&atc.enc->ch_layout, &atc.dec->ch_layout)) < 0)
		return fail(ret);
	atc.enc->time_base = av_make_q(1, atc.enc->sample_rate);

	/* The aac encoder limits a frame to 6144 bits per channel (about
	 * 48 kbit/s per channel at 8 kHz); stay below that. */
	int64_t bit_rate = 32000LL * channels;
	if (bit_rate > 4000LL * atc.enc->sample_rate * channels / 1024)
		bit_rate = 4000LL * atc.enc->sample_rate * channels / 1024;
	atc.enc->bit_rate = FFMIN(FFMAX(bit_rate, (int64_t)16000), (int64_t)128000);

	/* Must be set before avcodec_open2() so the encoder emits extradata */
	if (out_ctx->oformat->flags & AVFMT_GLOBALHEADER)
		atc.enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	if ((ret = avcodec_open2(atc.enc, enc, NULL)) < 0)
		return fail(ret);

	atc.frame_size = atc.enc->frame_size > 0 ? atc.enc->frame_size : 1024;
	atc.enc_frame->nb_samples = atc.frame_size;
	atc.enc_frame->format = atc.enc->sample_fmt;
	atc.enc_frame->sample_rate = atc.enc->sample_rate;
	if ((ret = av_channel_layout_copy(&atc.enc_frame->ch_layout, &atc.enc->ch_layout)) < 0 ||
	    (ret = av_frame_get_buffer(atc.enc_frame, 0)) < 0)
		return fail(ret);

	if ((ret = swr_alloc_set_opts2(&atc.swr, &atc.enc->ch_layout, atc.enc->sample_fmt,
				       atc.enc->sample_rate, &atc.dec->ch_layout,
				       atc.dec->sample_fmt, atc.dec->sample_rate, 0, NULL)) < 0 ||
	    (ret = swr_init(atc.swr)) < 0)
		return fail(ret);

	atc.fifo = av_audio_fifo_alloc(atc.enc->sample_fmt, channels, atc.frame_size * 4);
	if (!atc.fifo)
		return fail(AVERROR(ENOMEM));

	atc.next_pts = AV_NOPTS_VALUE;
	audio_transcode_active = true;
	return 0;
}

/* Resample one decoded frame into the FIFO (frame == NULL drains the
 * resampler's internal delay). Returns samples written or a negative error. */
int media_writer::audio_convert_frame(AVFrame *frame)
{
	int nb_in = frame ? frame->nb_samples : 0;
	int max_out = swr_get_out_samples(atc.swr, nb_in);
	uint8_t **out = NULL;
	int ret;

	if (max_out < 0)
		return max_out;
	if (max_out == 0)
		return 0;
	ret = av_samples_alloc_array_and_samples(&out, NULL, atc.enc->ch_layout.nb_channels,
						 max_out, atc.enc->sample_fmt, 0);
	if (ret < 0)
		return ret;

	ret = swr_convert(atc.swr, out, max_out,
			  frame ? (const uint8_t **)frame->extended_data : NULL, nb_in);
	if (ret > 0 && av_audio_fifo_write(atc.fifo, (void **)out, ret) < 0)
		ret = AVERROR(ENOMEM);

	av_freep(&out[0]);
	av_freep(&out);
	return ret;
}

int media_writer::audio_drain_decoder()
{
	int ret;
	while ((ret = avcodec_receive_frame(atc.dec, atc.dec_frame)) >= 0) {
		ret = audio_convert_frame(atc.dec_frame);
		av_frame_unref(atc.dec_frame);
		if (ret < 0)
			return ret;
	}
	return (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) ? 0 : ret;
}

/* Receive every packet the encoder has ready and mux it */
int media_writer::audio_drain_encoder()
{
	int ret;
	while ((ret = avcodec_receive_packet(atc.enc, atc.pkt)) >= 0) {
		if (!mux_encoded_audio_packet(atc.pkt))
			return AVERROR(EIO);
	}
	return (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) ? 0 : ret;
}

/* Encode every complete frame sitting in the FIFO */
int media_writer::audio_encode_fifo()
{
	int ret;
	while (av_audio_fifo_size(atc.fifo) >= atc.frame_size) {
		if ((ret = av_frame_make_writable(atc.enc_frame)) < 0)
			return ret;
		atc.enc_frame->nb_samples = atc.frame_size;
		if (av_audio_fifo_read(atc.fifo, (void **)atc.enc_frame->extended_data, atc.frame_size) < atc.frame_size)
			return AVERROR(EIO);
		atc.enc_frame->pts = atc.next_pts;
		atc.next_pts += atc.frame_size;

		if ((ret = avcodec_send_frame(atc.enc, atc.enc_frame)) < 0 ||
		    (ret = audio_drain_encoder()) < 0)
			return ret;
	}
	return 0;
}

bool media_writer::audio_transcode_packet(const stream_packet &pkt)
{
	if (!out_ctx || !audio_st || !header_written)
		return true;
	/* An empty packet would be taken for end-of-stream by the decoder */
	if (pkt.size == 0 || pkt.size > (unsigned)INT_MAX || !pkt.data())
		return true;

	int64_t ts = pkt.pts != AV_NOPTS_VALUE ? pkt.pts : pkt.dts;
	if (atc.next_pts == AV_NOPTS_VALUE) {
		/* Anchor the audio timeline to the first packet; video shares it */
		atc.next_pts = av_rescale_q(ts != AV_NOPTS_VALUE ? ts : 0, AV_TIME_BASE_Q, atc.enc->time_base);
	} else if (ts != AV_NOPTS_VALUE) {
		/* Resync across a genuine gap in the source, otherwise advance
		 * strictly by sample count so rounding never accumulates. */
		int64_t expected = atc.next_pts + av_audio_fifo_size(atc.fifo);
		int64_t expected_us = av_rescale_q(expected, atc.enc->time_base, AV_TIME_BASE_Q);
		if (expected_us != AV_NOPTS_VALUE && ts > expected_us &&
		    (uint64_t)ts - (uint64_t)expected_us > (uint64_t)(2 * AV_TIME_BASE)) {
			time_t now = time(nullptr);
			if (now - atc.last_gap_warning >= 30) {
				bc_log(Warning, "Audio timestamp gap on stream %d, resynchronizing", audio_st->index);
				atc.last_gap_warning = now;
			}
			int64_t resync_pts = av_rescale_q(ts, AV_TIME_BASE_Q, atc.enc->time_base);
			if (resync_pts != AV_NOPTS_VALUE)
				atc.next_pts = resync_pts - av_audio_fifo_size(atc.fifo);
		}
	}

	AVPacket *ipkt = av_packet_alloc();
	if (!ipkt)
		return true;
	if (av_new_packet(ipkt, pkt.size) < 0) {
		av_packet_free(&ipkt);
		return true;
	}
	memcpy(ipkt->data, pkt.data(), pkt.size);

	int ret = avcodec_send_packet(atc.dec, ipkt);
	av_packet_free(&ipkt);
	if (ret >= 0)
		ret = audio_drain_decoder();
	if (ret >= 0)
		ret = audio_encode_fifo();
	if (ret >= 0)
		audio_frames_fed = true;

	if (ret < 0) {
		/* Bad audio must never stop the video recording */
		time_t now = time(nullptr);
		if (now - atc.last_transcode_warning >= 30) {
			char err[128];
			av_strerror(ret, err, sizeof(err));
			bc_log(Warning, "Audio transcode failed, dropping audio data: %s (%d)", err, ret);
			atc.last_transcode_warning = now;
		}
	}
	return true;
}

/* Mux one AAC packet. Timestamps are already on the sample clock, so the
 * video-oriented timestamp adjustments in write_packet() must not run: the
 * encoder priming packet legitimately has a negative pts/dts, which
 * write_packet() would clamp to 0, and its fallback step assumes 1/30 s
 * instead of frame_size samples. With avoid_negative_ts=+make_zero
 * libavformat shifts the whole file timeline instead, which keeps audio and
 * video in sync. */
bool media_writer::mux_encoded_audio_packet(AVPacket *epkt)
{
	int64_t &last_dts = last_mux_dts[AVMEDIA_TYPE_AUDIO];

	av_packet_rescale_ts(epkt, atc.enc->time_base, audio_st->time_base);
	epkt->stream_index = audio_st->index;
	if (epkt->dts == AV_NOPTS_VALUE)
		epkt->dts = epkt->pts;

	if (epkt->dts != AV_NOPTS_VALUE && last_dts != AV_NOPTS_VALUE && epkt->dts <= last_dts) {
		int64_t step = epkt->duration > 0 ? epkt->duration :
			av_rescale_q(atc.frame_size, atc.enc->time_base, audio_st->time_base);
		if (step <= 0)
			step = 1;
		epkt->dts = last_dts + step;
	}
	if (epkt->pts == AV_NOPTS_VALUE || epkt->pts < epkt->dts)
		epkt->pts = epkt->dts;

	int64_t dts = epkt->dts;
	int ret = av_interleaved_write_frame(out_ctx, epkt);
	if (ret < 0) {
		time_t now = time(nullptr);
		if (now - atc.last_mux_error >= 30) {
			bc_avlog(ret, "Error writing audio frame to recording");
			atc.last_mux_error = now;
		}
		return false;
	}
	last_dts = dts;
	return true;
}

/* Push everything still buffered in the audio chain through the encoder;
 * runs before the trailer is written. */
void media_writer::audio_transcode_flush()
{
	if (avcodec_send_packet(atc.dec, NULL) >= 0)
		audio_drain_decoder();
	while (audio_convert_frame(NULL) > 0)
		;
	if (audio_encode_fifo() < 0)
		return;

	int remaining = av_audio_fifo_size(atc.fifo);
	if (remaining > 0 && av_frame_make_writable(atc.enc_frame) >= 0 &&
	    av_audio_fifo_read(atc.fifo, (void **)atc.enc_frame->extended_data, remaining) == remaining) {
		if (atc.enc->codec->capabilities &
		    (AV_CODEC_CAP_SMALL_LAST_FRAME | AV_CODEC_CAP_VARIABLE_FRAME_SIZE)) {
			atc.enc_frame->nb_samples = remaining;
		} else {
			av_samples_set_silence(atc.enc_frame->extended_data, remaining,
				atc.frame_size - remaining, atc.enc->ch_layout.nb_channels,
				atc.enc->sample_fmt);
			atc.enc_frame->nb_samples = atc.frame_size;
		}
		atc.enc_frame->pts = atc.next_pts;
		if (avcodec_send_frame(atc.enc, atc.enc_frame) >= 0)
			audio_drain_encoder();
	}

	if (avcodec_send_frame(atc.enc, NULL) >= 0)
		audio_drain_encoder();
}

void media_writer::close()
{
	/* The audio chain must be flushed while the muxer is still usable */
	if (header_written && out_ctx && out_ctx->pb && audio_st &&
	    audio_transcode_active && audio_frames_fed)
		audio_transcode_flush();
	audio_transcode_free();
	header_written = false;

	video_st = audio_st = NULL;
	for (int i = 0; i < sizeof(last_mux_dts)/sizeof(last_mux_dts[0]); i++) {
		last_mux_dts[i] = AV_NOPTS_VALUE;
		frame_rate_warned[i] = false;
		timestamp_gap_warned[i] = false;
		last_timestamp_warning[i] = 0;
		dts_stall_streak[i] = 0;
	}

	if (out_ctx)
	{
		// SAFE CLEANUP: Add null pointer checks before accessing context
		if (out_ctx->pb) {
			// Only write trailer if the context is still valid
			if (out_ctx->nb_streams > 0 && out_ctx->streams[0]) {
				av_write_trailer(out_ctx);
			}
			avio_close(out_ctx->pb);
		}

		avformat_free_context(out_ctx);
		out_ctx = NULL;
	}
}

#define MKDIR_RECURSIVE_DEPTH 25

/* XXX: this function doesn't belong here */
int bc_mkdir_recursive(char *path)
{
	unsigned int depth = 0;
	char *bp[MKDIR_RECURSIVE_DEPTH];

	while (depth <= MKDIR_RECURSIVE_DEPTH)
	{
		if (!mkdir(path, 0750) || errno == EEXIST)
		{
			if (!depth) return 0;

			/* Continue with next child */
			*bp[--depth] = '/';
			continue;
		}

		if (errno != ENOENT)
			goto error;

		/* Missing parent, try to make it */
		bp[depth] = strrchr(path, '/');
		if (!bp[depth] || bp[depth] == path)
		{
			errno = EINVAL;
			goto error;
		}

		*bp[depth++] = 0;
	}

	bc_log(Error, "mkdir_recursive: path too deep: %s", path);

 error:
	/* Revert path string to it's original state */
	while (depth--)
		*bp[depth] = '/';

	return -1;
}

#if 0 /* XXX unused */
static int setup_solo_output(struct bc_record *bc_rec, AVFormatContext *oc)
{
	AVStream *st;
	int fden   = bc_rec->bc->v4l2.vparm.parm.capture.timeperframe.denominator;
	int fnum   = bc_rec->bc->v4l2.vparm.parm.capture.timeperframe.numerator;
	int width  = bc_rec->bc->v4l2.vfmt.fmt.pix.width;
	int height = bc_rec->bc->v4l2.vfmt.fmt.pix.height;

	/* Setup new video stream */
	if ((st = avformat_new_stream(oc, NULL)) == NULL)
		return -1;

	st->time_base.den = fden;
	st->time_base.num = fnum;

	if (bc_rec->bc->v4l2.codec_id == AV_CODEC_ID_NONE) {
		bc_dev_warn(bc_rec, "Invalid CODEC, assuming H264");
		st->codec->codec_id = AV_CODEC_ID_H264;
	} else
		st->codec->codec_id = bc_rec->bc->v4l2.codec_id;

	/* h264 requires us to work around libavcodec broken defaults */
	if (st->codec->codec_id == AV_CODEC_ID_H264) {
		st->codec->me_range = 16;
		st->codec->me_subpel_quality = 7;
		st->codec->qmin = 10;
		st->codec->qmax = 51;
		st->codec->max_qdiff = 4;
		st->codec->qcompress = 0.6;
		st->codec->i_quant_factor = 0.71;
		st->codec->b_frame_strategy = 1;
	}

	st->codec->codec_type = AVMEDIA_TYPE_VIDEO;
	st->codec->pix_fmt = AV_PIX_FMT_YUV420P;
	st->codec->width = width;
	st->codec->height = height;
	st->codec->time_base.num = fnum;
	st->codec->time_base.den = fden;

	if (oc->oformat->flags & AVFMT_GLOBALHEADER)
		st->codec->flags |= CODEC_FLAG_GLOBAL_HEADER;

	st = NULL;

	/* We don't fail when this happens. Video with no sound is
	 * better than no video at all. */
	if (!bc_rec->cfg.aud_disabled && bc_alsa_open(bc_rec))
		bc_alsa_close(bc_rec);

	/* Setup new audio stream */
	if (has_audio(bc_rec)) {
		enum AVCodecID codec_id = AV_CODEC_ID_PCM_S16LE;

		/* If we can't find an encoder, just skip it */
		if (avcodec_find_encoder(codec_id) == NULL) {
			bc_dev_warn(bc_rec, "Failed to find audio codec (%08x) "
				"so not recording", codec_id);
			goto no_audio;
		}

		if ((st = avformat_new_stream(oc, NULL)) == NULL)
			goto no_audio;
		st->codec->codec_id = codec_id;
		st->codec->codec_type = AVMEDIA_TYPE_AUDIO;

		st->codec->sample_rate = 8000;
		st->codec->sample_fmt = AV_SAMPLE_FMT_S16;
		st->codec->channels = 1;
		st->codec->time_base = (AVRational){1, 8000};

		if (oc->oformat->flags & AVFMT_GLOBALHEADER)
			st->codec->flags |= CODEC_FLAG_GLOBAL_HEADER;
no_audio:
		st = NULL;
	}

	return 0;
}

int setup_out_ctx(struct bc_record *bc_rec, struct AVFormatContext *oc)
{
	struct bc_handle *bc = bc_rec->bc;
	if (bc->type == BC_DEVICE_LAVF)
		return bc->input->setup_output(oc);
	else if (bc->type == BC_DEVICE_V4L2 && (bc->cam_caps & BC_CAM_CAP_SOLO))
		return setup_solo_output(bc_rec, oc);
	else
		return -1;
}
#endif

int media_writer::open(const std::string &path, const stream_properties &properties)
{
	if (out_ctx) return 0;
	char error[512];
	int ret = 0;

	// Reset warning flags for new recording session
	for (int i = 0; i < 2; i++) {
		frame_rate_warned[i] = false;
		timestamp_gap_warned[i] = false;
		last_timestamp_warning[i] = 0;
		dts_stall_streak[i] = 0;
	}

	AVDictionary *muxer_opts = NULL;
	AVCodec *codec;

	/* Get the output format */
	const AVOutputFormat *fmt_out = av_guess_format("mp4", NULL, "video/mp4");
	if (fmt_out == NULL)
	{
		bc_log(Error, "media_writer: MP4 output format is not found!");
		errno = EINVAL;

		close();
		return -1;
	}

	avformat_alloc_output_context2(&out_ctx, fmt_out, NULL, path.c_str());
	if (out_ctx == NULL)
	{
		close();
		return -1;
	}

	video_st = avformat_new_stream(out_ctx, NULL);
	if (!video_st)
	{
		close();
		return -1;
	}

	properties.video.apply(video_st->codecpar);

	/* Carry the input frame rate onto the output stream: copy-remux
	 * leaves avg_frame_rate unset, which forced every timestamp
	 * adjustment onto a 30fps assumption (issue #768 follow-up). */
	if (properties.video.frame_rate.num > 0 && properties.video.frame_rate.den > 0)
		video_st->avg_frame_rate = properties.video.frame_rate;

	/* Setup audio stream if available */
	audio_st = NULL;
	if (properties.has_audio())
	{
		// Validate audio stream compatibility before creating it
		if (is_audio_stream_compatible(properties.audio)) {
			bool transcode = audio_needs_transcode(properties.audio.codec_id);
			if (transcode && audio_transcode_init(properties.audio) < 0) {
				bc_log(Warning, "Audio transcoding is unavailable, recording video only");
			} else {
				// Only create audio stream if it's compatible
				AVStream *tmp_audio_st = avformat_new_stream(out_ctx, NULL);
				if (!tmp_audio_st) {
					bc_log(Warning, "Audio stream could not be created, recording video only");
					audio_transcode_free();
				} else if (transcode) {
					/* The muxer receives AAC, not the camera's codec */
					if (avcodec_parameters_from_context(tmp_audio_st->codecpar, atc.enc) < 0) {
						close();
						return -1;
					}
					tmp_audio_st->time_base = atc.enc->time_base;
					bc_log(Info, "Audio stream configured: %s transcoded to AAC, %d Hz, %d channels",
						avcodec_get_name(properties.audio.codec_id),
						atc.enc->sample_rate, atc.enc->ch_layout.nb_channels);
					audio_st = tmp_audio_st;
				} else {
					// Apply the actual audio properties from the stream
					properties.audio.apply(tmp_audio_st->codecpar);
					bc_log(Info, "Audio stream configured: %s, %d Hz, %d channels", 
						avcodec_get_name(properties.audio.codec_id),
						properties.audio.sample_rate,
						properties.audio.channels);
					audio_st = tmp_audio_st;
				}
			}
		} else {
			bc_log(Info, "Audio stream discarded due to compatibility issues, recording video only");
		}
	}

	/* Open output file */
	if ((ret = avio_open(&out_ctx->pb, path.c_str(), AVIO_FLAG_WRITE)) < 0)
	{
		av_strerror(ret, error, sizeof(error));
		bc_log(Error, "Cannot open media output file %s: %s (%d)",
			   path.c_str(), error, ret);

		close();
		return -1;
	}

	this->recording_path = path;
	av_dict_set(&muxer_opts, "avoid_negative_ts", "+make_zero", 0);

	ret = avformat_write_header(out_ctx, &muxer_opts);
	av_dict_free(&muxer_opts);

	if (ret)
	{
		av_strerror(ret, error, sizeof(error));
		if (audio_st) {
			audio_transcode_free();
			// Try again without audio
			bc_log(Warning, "Audio stream initialization failed (muxer error), recording video only: %s (%d)", error, ret);
			// Remove audio stream and try again
			for (unsigned int i = 0; i < out_ctx->nb_streams; i++) {
				if (out_ctx->streams[i] == audio_st) {
					for (unsigned int j = i; j < out_ctx->nb_streams - 1; j++) {
						out_ctx->streams[j] = out_ctx->streams[j + 1];
					}
					out_ctx->nb_streams--;
					break;
				}
			}
			audio_st = NULL;
			// Try header again
			ret = avformat_write_header(out_ctx, NULL);
			if (ret) {
				bc_log(Error, "Failed to init muxer for output file %s (video only): %s (%d)",
					recording_path.c_str(), error, ret);
				avio_closep(&out_ctx->pb);
				close();
				return -1;
			}
		} else {
			bc_log(Error, "Failed to init muxer for output file %s: %s (%d)",
				recording_path.c_str(), error, ret);
			avio_closep(&out_ctx->pb);
			close();
			return -1;
		}
	}

	header_written = true;

	// CRITICAL SAFETY CHECK: Validate stream initialization
	if (!out_ctx || out_ctx->nb_streams == 0 || !out_ctx->streams[0]) {
		bc_log(Error, "Stream validation failed after muxer initialization: out_ctx=%p, nb_streams=%d", 
		       out_ctx, out_ctx ? out_ctx->nb_streams : -1);
		close();
		return -1;
	}

	// Validate video stream is accessible
	if (video_st && video_st->index >= 0 && video_st->index < out_ctx->nb_streams) {
		if (out_ctx->streams[video_st->index] != video_st) {
			bc_log(Error, "Video stream index mismatch: expected=%d, actual=%d", 
			       video_st->index, out_ctx->streams[video_st->index] ? out_ctx->streams[video_st->index]->index : -1);
			close();
			return -1;
		}
	} else {
		bc_log(Error, "Video stream not accessible after muxer initialization");
		close();
		return -1;
	}

	// Validate audio stream is accessible (if present)
	if (audio_st && audio_st->index >= 0 && audio_st->index < out_ctx->nb_streams) {
		if (out_ctx->streams[audio_st->index] != audio_st) {
			bc_log(Warning, "Audio stream index mismatch after muxer initialization, recording video only");
			audio_transcode_free();
			audio_st = NULL;
		}
	}

	return 0;
}

///////////////////////////////////////////////////////////////
// S.K. >> Implementation of separated snapshot writer
///////////////////////////////////////////////////////////////

snapshot_writer::snapshot_writer(const char *path)
{
	output_path = std::string(path);
}

snapshot_writer::~snapshot_writer()
{
	cleanup();
}

void snapshot_writer::cleanup(bool flush)
{
	destroy_encoder(flush);
	destroy_decoder();
	destroy_muxer();
}

void snapshot_writer::destroy_encoder(bool flush)
{
	if (encoder != NULL)
	{
		if (flush)
		{
			AVPacket avpkt;
			av_init_packet(&avpkt);

			int ret = avcodec_send_frame(encoder, NULL);
			while (ret >= 0)
			{
				ret = avcodec_receive_packet(encoder, &avpkt);
				if (ret < 0) break;
				av_packet_unref(&avpkt);
			}
		}

		avcodec_close(encoder);
		av_freep(&encoder);
		encoder = NULL;
	}

	if (output_file != NULL)
	{
		fclose(output_file);
		output_file = NULL;
	}
}

void snapshot_writer::destroy_decoder(void)
{
	if (decoder != NULL)
	{
		av_freep(&decoder->extradata);
		decoder->extradata_size = 0;

		avcodec_close(decoder);
		av_freep(&decoder);
		decoder = NULL;
	}
}

void snapshot_writer::destroy_muxer()
{
	if (out_ctx)
	{
		if (out_ctx->pb)
			av_write_trailer(out_ctx);

		if (out_ctx->pb)
			avio_close(out_ctx->pb);

		avformat_free_context(out_ctx);
		out_ctx = NULL;
	}
}

int snapshot_writer::feed(const stream_packet &pkt)
{
	int ret = push_packet(pkt);
	if (!ret) bc_log(Debug, "Fed snapshot decoder with a frame and got picture");
	else if (ret < 0) bc_log(Error, "Feeding snapshot decoder failed");
	else bc_log(Debug, "Fed frame to snapshot decoder but it needs more");
	return ret;
}

int snapshot_writer::init_decoder(const stream_packet &pkt)
{
	if (decoder != NULL) return 0;

	std::shared_ptr<const stream_properties> properties = pkt.properties();
	const AVCodec *codec = avcodec_find_decoder(properties->video.codec_id);

	if (!codec || !(decoder = avcodec_alloc_context3(codec)))
	{
		bc_log(Error, "Failed to allocate snapshot decoder context");
		return -1;
	}

	properties->video.apply(decoder);
	AVDictionary *decoder_opts = NULL;
	av_dict_set(&decoder_opts, "refcounted_frames", "1", 0);

	int ret = avcodec_open2(decoder, codec, &decoder_opts);
	av_dict_free(&decoder_opts);

	if (ret < 0)
	{
		bc_avlog(ret, "Failed to initialize snapshot decoder context");
		av_free(decoder);
		decoder = NULL;
	}

	return ret;
}

/*
 * @return negative on failure, 0 if we have picture, positive if no picture so far
 */
int snapshot_writer::push_packet(const stream_packet &pkt)
{
	int ret = init_decoder(pkt);
	if (ret < 0) return ret;

	AVPacket packet;
	av_init_packet(&packet);

	packet.flags        = pkt.is_key_frame() ? AV_PKT_FLAG_KEY : 0;
	/* Setting DTS from PTS is silly, but in curent scheme DTS is lost.
	 * Should work for decoding one frame right after keyframe (most of time?) */
	packet.dts          = pkt.pts;
	packet.pts          = pkt.pts;
	packet.data         = const_cast<uint8_t*>(pkt.data());
	packet.size         = pkt.size;

	ret = avcodec_send_packet(decoder, &packet);
	if (ret < 0)
	{
		bc_avlog(ret, "avcodec_send_packet failed for snapshot");
		return ret;
	}

	AVFrame *frame = av_frame_alloc();
	if (!frame) return AVERROR(ENOMEM);

	bool got_frame = false;
	bool frame_done = false;

	while (ret >= 0)
	{
		ret = avcodec_receive_frame(decoder, frame);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
		{
			ret = 1;
			break;
		}

		if (ret < 0)
		{
			if (got_frame)
			{
				ret = 0;
				break;
			}

			bc_avlog(ret, "avcodec_receive_frame failed");
			break;
		}

		got_frame = true;
		ret = write_frame(frame);

		if (ret < 0)
		{
			bc_log(Error, "failed to write snapshot frame");
			break;
		}
		else if (ret > 0)
		{
			av_frame_unref(frame);
			continue;
		}

		break;
	}

	av_frame_free(&frame);
	return ret;
}

int snapshot_writer::init_encoder(int width, int height)
{
	if (encoder == NULL)
	{
		const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
		if (!codec || !(encoder = avcodec_alloc_context3(codec)))
		{
			bc_log(Bug, "Failed to allocate encoder context for snapshot");
			return -1;
		}

		encoder->width   = width;
		encoder->height  = height;
		encoder->pix_fmt = AV_PIX_FMT_YUVJ420P;
		encoder->mb_lmin = encoder->qmin * FF_QP2LAMBDA;
		encoder->mb_lmax = encoder->qmax * FF_QP2LAMBDA;
		encoder->flags  |= AV_CODEC_FLAG_QSCALE;
		encoder->global_quality = encoder->qmin * FF_QP2LAMBDA;
		encoder->time_base.num = 1;
		encoder->time_base.den = 30000;

		int ret = avcodec_open2(encoder, codec, NULL);
		if (ret < 0)
		{
			bc_avlog(ret, "Failed to init encoding codec for snapshot");
			return -1;
		}
	}

	if (output_file == NULL)
	{
		output_file = fopen(output_path.c_str(), "w");
		if (output_file == NULL)
		{
			bc_log(Error, "Failed to open snapshot file: '%s' (%s)",
				output_path.c_str(), strerror(errno));
			return -1;
		}
	}

	return 0;
}

AVFrame* snapshot_writer::scale_frame(AVFrame *rawFrame, bool &allocated)
{
	// No actual size rescaling takes place here (it could though),
	// just pixel format change for compatibility with JPEG file format.
	AVFrame *frame = av_frame_alloc();
	if (frame == NULL)
	{
		bc_log(Error, "Failed to allocate frame for scaling: %s", strerror(errno));
		return NULL;
	}
	frame->format = AV_PIX_FMT_YUVJ420P;
	frame->width = rawFrame->width;
	frame->height = rawFrame->height;

	if (rawFrame->format != frame->format)
	{
		SwsContext *sws = NULL;
		sws = sws_getCachedContext(NULL,
				rawFrame->width, rawFrame->height, (AVPixelFormat)rawFrame->format,
				rawFrame->width, rawFrame->height, (AVPixelFormat)frame->format,
				SWS_BICUBIC, NULL, NULL, NULL);

		if (sws == NULL)
		{
			bc_log(Bug, "Failed to convert pixel format for JPEG (format is %d)", rawFrame->format);
			av_frame_free(&frame);
			return NULL;
		}

		int ret = av_image_alloc( frame->data, frame->linesize,
			rawFrame->width, rawFrame->height, (AVPixelFormat)frame->format, 4);

		if (ret < 0)
		{
			bc_log(Error, "Failed to allocate picture for scaling: %s", strerror(errno));
			sws_freeContext(sws);
			av_frame_free(&frame);
			return NULL;
		}

		sws_scale(sws,
			(const uint8_t**)rawFrame->data,
			rawFrame->linesize, 0,
			rawFrame->height,
			frame->data,
			frame->linesize);
		sws_freeContext(sws);

		allocated = true;
		return frame;
	}

	av_frame_move_ref(frame, rawFrame);
	allocated = false;
	return frame;
}

/*
 * @return negative on error, 0 otherwise
 */
int snapshot_writer::write_frame(AVFrame *rawFrame)
{
	int ret = init_encoder(rawFrame->width, rawFrame->height);
	if (ret < 0) return -1;

	AVPacket avpkt;
	av_init_packet(&avpkt);

	avpkt.size = 0;
	avpkt.data = NULL;
	FILE *file = NULL;

	bool allocated = false;
	bool got_pkt = false;

	AVFrame *frame = scale_frame(rawFrame, allocated);
	if (frame == NULL) return -1;

	ret = avcodec_send_frame(encoder, frame);
	if (ret < 0)
	{
		bc_avlog(ret, "avcodec_send_frame: snapshot encoding failed");
		if (allocated) av_freep(&frame->data[0]);
		av_frame_free(&frame);
		return -1;
	}

	while (ret >= 0)
	{
		ret = avcodec_receive_packet(encoder, &avpkt);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
		{
			ret = got_pkt ? 0 : 1;
			break;
		}

		if (ret < 0)
		{
			if (got_pkt)
			{
				ret = 0;
				break;
			}

			bc_avlog(ret, "avcodec_receive_packet: snapshot encoding failed");
			break;
		}

		assert(avpkt.size && avpkt.data);
		got_pkt = true;

		if (fwrite(avpkt.data, 1, avpkt.size, output_file) < (unsigned)avpkt.size)
		{
			bc_log(Error, "Failed to write snapshot file: %s", strerror(errno));
			ret = -1;
			break;
		}
	}

	if (allocated) av_freep(&frame->data[0]);
	av_frame_free(&frame);
	av_packet_unref(&avpkt);
	return ret;
}

///////////////////////////////////////////////////////////////
// S.K. >> END-OF: Implementation of separated snapshot writer
///////////////////////////////////////////////////////////////
