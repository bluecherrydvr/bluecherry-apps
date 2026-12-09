#ifndef MEDIA_WRITER_H
#define MEDIA_WRITER_H

#include <string>

#include "libbluecherry.h"

struct AVFormatContext;
struct AVStream;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct AVAudioFifo;

class media_writer
{
public:
	media_writer();
	~media_writer();

	int open(const std::string &file_path, const stream_properties &properties);
	void close();

	bool write_packet(const stream_packet &pkt);

protected:
	AVFormatContext *out_ctx = NULL;
	AVStream *video_st = NULL;
	AVStream *audio_st = NULL;
	std::string recording_path;

	/* Control monotonicity of timestamps we feed to muxer, the same way as in ffmpeg_mux.c in ffmpeg.*/
	int64_t last_mux_dts[2] = {0, 0};
	
	/* Track logging state to prevent spam */
	bool frame_rate_warned[2] = {false, false};
	bool timestamp_gap_warned[2] = {false, false};
	time_t last_timestamp_warning[2] = {0, 0};
	/* Consecutive out-of-order adjustments; sustained stalls demote
	 * from Warning to a one-time Info plus Debug (issue #768). */
	int dts_stall_streak[2] = {0, 0};

	/* G.711 audio cannot be stream-copied into MP4, so it is decoded and
	 * re-encoded to AAC (issue #760). Everything is NULL/false unless
	 * audio_transcode_active. */
	struct audio_transcode {
		AVCodecContext *dec = NULL;
		AVCodecContext *enc = NULL;
		SwrContext *swr = NULL;
		AVAudioFifo *fifo = NULL;
		AVFrame *dec_frame = NULL;
		AVFrame *enc_frame = NULL;
		AVPacket *pkt = NULL;
		int frame_size = 0;
		/* pts of the next sample to encode, in enc->time_base */
		int64_t next_pts = AV_NOPTS_VALUE;
		/* rate limiters for log messages (30 s), see media_writer.cpp */
		time_t last_gap_warning = 0;
		time_t last_transcode_warning = 0;
		time_t last_mux_error = 0;
	} atc;
	bool audio_transcode_active = false;
	bool audio_frames_fed = false;
	/* True once avformat_write_header() has succeeded */
	bool header_written = false;

	int audio_transcode_init(const stream_properties::audio_properties &audio);
	void audio_transcode_free();
	bool audio_transcode_packet(const stream_packet &pkt);
	int audio_convert_frame(AVFrame *frame);
	int audio_drain_decoder();
	int audio_encode_fifo();
	int audio_drain_encoder();
	void audio_transcode_flush();
	bool mux_encoded_audio_packet(AVPacket *epkt);
};

class snapshot_writer
{
public:
	snapshot_writer(const char *outfile);
	~snapshot_writer();

	int feed(const stream_packet &pkt);

protected:
	AVFormatContext *out_ctx = NULL;
	AVCodecContext *decoder = NULL;
	AVCodecContext *encoder = NULL;

	FILE *output_file = NULL;
	std::string output_path;

	int init_encoder(int width, int height);
	int init_decoder(const stream_packet &pkt);
	int push_packet(const stream_packet &pkt);

	AVFrame* scale_frame(AVFrame *rawFrame, bool &allocated);
	int write_frame(AVFrame *frame);

	void cleanup(bool flush = false);
	void destroy_encoder(bool flush = false);
	void destroy_decoder(void);
	void destroy_muxer(void);
};

#endif

